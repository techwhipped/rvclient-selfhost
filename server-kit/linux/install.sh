#!/bin/sh
# rVclient self-host game server for Linux: installs your game copy + the server kit and runs them in a container
# (Docker or Podman, the game server under Wine). Run it from the unpacked server kit:
#
#   sudo sh linux/install.sh                         asks for everything
#   sudo sh linux/install.sh --game /path/to/Rumbleverse-or.zip \
#        --backend http://YOUR-BACKEND:9977 --box my-box --key BOXKEY --yes
#   sudo sh linux/install.sh update                  copies a newer kit's files in and restarts
#   sudo sh linux/install.sh uninstall [--purge]     stops and removes the container (--purge also deletes the data)
#
# With a host key (--backend --box --key) you add the game servers in the admin panel and they start here by themselves.
# Without one: --modes solo,playground [--spares yes].
#
# Options: --data DIR (default /opt/rvserver)  --name NAME (container, default rvserver)
set -eu

KIT=$(cd "$(dirname "$0")/.." && pwd)
DATA=/opt/rvserver
NAME=rvserver
IMAGE=rvclient-selfhost-server
GAME="" MODES="" SPARES="" BACKEND="" BOX="" KEY="" YES=0 PURGE=0 CMD=install

while [ $# -gt 0 ]; do
    case "$1" in
        install|update|uninstall) CMD=$1 ;;
        --game) GAME=$2; shift ;;
        --data) DATA=$2; shift ;;
        --name) NAME=$2; shift ;;
        --modes) MODES=$2; shift ;;
        --spares) SPARES=$2; shift ;;
        --backend) BACKEND=$2; shift ;;
        --box) BOX=$2; shift ;;
        --key) KEY=$2; shift ;;
        --yes|-y) YES=1 ;;
        --purge) PURGE=1 ;;
        -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

say() { printf '\n== %s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
ask() {   # ask VAR "question" "default"
    eval "cur=\${$1}"
    [ -n "$cur" ] && return 0
    if [ "$YES" = 1 ]; then eval "$1=\$3"; return 0; fi
    printf '%s [%s]: ' "$2" "$3"
    read -r ans || ans=""
    [ -z "$ans" ] && ans=$3
    eval "$1=\$ans"
}

if command -v docker >/dev/null 2>&1; then RT=docker
elif command -v podman >/dev/null 2>&1; then RT=podman
else die "Docker or Podman is needed. Debian/Ubuntu: sudo apt install docker.io   Fedora: sudo dnf install podman"; fi
$RT info >/dev/null 2>&1 || die "$RT is installed but not running (or needs sudo). Start it: sudo systemctl start docker"
WIN64=$DATA/game/Rumbleverse/Binaries/Win64

if [ "$CMD" = uninstall ]; then
    $RT rm -f "$NAME" >/dev/null 2>&1 && echo "container $NAME removed" || echo "no container $NAME"
    if [ "$PURGE" = 1 ]; then rm -rf "$DATA"; echo "deleted $DATA"; else echo "your game copy and settings stay in $DATA (--purge deletes them)"; fi
    exit 0
fi

for f in Win64/Server.dll Win64/dxgi.dll Win64/DList.ini RVSupervisor/rv-supervisor.mjs RVBoxAgent/box-agent.mjs linux/Containerfile linux/entrypoint.sh; do
    [ -f "$KIT/$f" ] || die "the server kit is incomplete: $f is missing (unpack the whole zip and run this from it)"
done

copy_kit() {
    say "Server kit -> $WIN64"
    for f in Server.dll dxgi.dll DList.ini; do cp -f "$KIT/Win64/$f" "$WIN64/$f"; done
    mkdir -p "$WIN64/RVSupervisor" "$WIN64/RVBoxAgent"
    cp -f "$KIT/RVSupervisor/rv-supervisor.mjs" "$WIN64/RVSupervisor/"
    cp -f "$KIT/RVBoxAgent/box-agent.mjs" "$WIN64/RVBoxAgent/"
    # A player install's mod files would load next to Server.dll: the server copy never has them.
    rm -f "$WIN64/Client.dll" "$WIN64/cnfg"
    for p in "$DATA/game/Rumbleverse/Content/Paks/"*_P.pak; do [ -f "$p" ] && mv -f "$p" "$p.rv-disabled" && echo "set aside mod pak $(basename "$p")"; done
    for c in "$KIT/configs/"Config.*.ini; do [ -f "$c" ] && cp -f "$c" "$WIN64/" && echo "config $(basename "$c")"; done
    return 0
}

build_and_run() {
    say "Building the container image ($RT)"
    $RT build -t "$IMAGE" -f "$KIT/linux/Containerfile" "$KIT/linux"
    say "Starting $NAME"
    $RT rm -f "$NAME" >/dev/null 2>&1 || true
    $RT run -d --name "$NAME" --network host --restart unless-stopped -v "$DATA:/data" "$IMAGE" >/dev/null
    echo "running. Logs: $RT logs -f $NAME"
}

if [ "$CMD" = update ]; then
    [ -f "$WIN64/RVSupervisor/ds-instances.json" ] || die "nothing installed in $DATA yet - run install first"
    copy_kit
    build_and_run
    exit 0
fi

# ---------------------------------------------------------------- install
say "rVclient self-host game server - Linux setup"
echo "You need your own copy of Rumbleverse (the game folder, or a zip of it). Nothing from the game is downloaded."
ask GAME "Your game folder or game zip" ""
[ -n "$GAME" ] || die "no game given (--game)"
echo
echo "Connect this machine to your admin panel: you then add game servers there, and they start here by themselves."
echo "In the panel: Hosts > Add a host, and copy the backend address, host id and key it shows (leave empty to skip)."
ask BACKEND "Backend address for game servers (http://host:port)" ""
if [ -n "$BACKEND" ]; then ask BOX "Host id" ""; ask KEY "Host key" ""; fi
if [ -n "$BACKEND" ] && [ -n "$BOX" ] && [ -n "$KEY" ]; then
    [ -n "$MODES" ] || MODES=none      # the panel adds the servers
else
    ask MODES "Modes to run (solo,duos,trios,squads,playground)" "solo,playground"
    ask SPARES "Warm spare for each Battle Royale mode (yes/no) - a second server on port+100 that takes players while the first restarts; 2.7 GB of memory each" "no"
fi
[ "$MODES" != none ] || MODES=""

mkdir -p "$DATA"
if [ -f "$WIN64/RumbleverseClient-Win64-Shipping.exe" ]; then
    say "A game copy is already in $DATA/game - keeping it"
else
    say "Copying your game into $DATA/game (about 15 GB)"
    rm -rf "$DATA/game.tmp"; mkdir -p "$DATA/game.tmp"
    if [ -d "$GAME" ]; then
        cp -a "$GAME/." "$DATA/game.tmp/"
    elif [ -f "$GAME" ]; then
        if command -v unzip >/dev/null 2>&1; then unzip -q "$GAME" -d "$DATA/game.tmp"
        elif command -v bsdtar >/dev/null 2>&1; then bsdtar -xf "$GAME" -C "$DATA/game.tmp"
        else die "unzip is needed for a zip (sudo apt install unzip)"; fi
    else die "$GAME is neither a folder nor a file"; fi
    exe=$(find "$DATA/game.tmp" -path '*Rumbleverse/Binaries/Win64/RumbleverseClient-Win64-Shipping.exe' | head -n 1)
    [ -n "$exe" ] || { rm -rf "$DATA/game.tmp"; die "no Rumbleverse/Binaries/Win64/RumbleverseClient-Win64-Shipping.exe in $GAME"; }
    root=$(dirname "$(dirname "$(dirname "$(dirname "$exe")")")")
    rm -rf "$DATA/game"; mv "$root" "$DATA/game"; rm -rf "$DATA/game.tmp"
fi
copy_kit

say "Servers"
token=$(head -c 24 /dev/urandom | od -An -tx1 | tr -d ' \n')
inst=""; ports=""
add() {   # id port gameMode config [spareOf]
    [ -n "$inst" ] && inst="$inst,"
    inst="$inst
    { \"id\": \"$1\", \"port\": $2, \"gameMode\": $3, \"config\": \"$4\"${5:+, \"spareOf\": \"$5\"} }"
    ports="$ports $2"
    echo "  $1 on UDP $2 ($4)"
}
for m in $(echo "$MODES" | tr ',' ' '); do
    case "$m" in
        solo) p=7777 g=1 ;; playground) p=7778 g=0 ;; duos) p=7779 g=2 ;; trios) p=7780 g=3 ;; squads) p=7781 g=4 ;;
        *) die "unknown mode $m (solo, duos, trios, squads, playground)" ;;
    esac
    add "$m-01" $p $g "Config.$m.ini"
    case "$SPARES" in y*|Y*) if [ "$m" != playground ]; then add "$m-01-spare" $((p + 100)) $g "Config.$m.ini" "$m-01"; fi ;; esac
done
cat > "$WIN64/RVSupervisor/ds-instances.json" <<EOF
{
  "exe": "../RumbleverseClient-Win64-Shipping.exe",
  "args": ["-log", "-nullrhi", "-nosound"],
  "wine": true,
  "adminPort": 9988,
  "adminToken": "$token",
  "modesFile": "modes.json",
  "launchGapSec": 15,
  "instances": [$inst
  ]
}
EOF
for m in $(echo "$MODES" | tr ',' ' '); do
    [ -f "$WIN64/Config.$m.ini" ] || echo "  note: no Config.$m.ini yet - download it from the admin panel into the kit's configs/ folder and run 'install.sh update', or let the box agent send it (pick this box under 'Runs on')"
done

if [ -n "$BACKEND" ] && [ -n "$BOX" ] && [ -n "$KEY" ]; then
    cat > "$WIN64/RVBoxAgent/box-agent.json" <<EOF
{ "backend": "$BACKEND", "box": "$BOX", "key": "$KEY", "supervisorConfig": "../RVSupervisor/ds-instances.json", "serverDir": ".." }
EOF
    chmod 600 "$WIN64/RVBoxAgent/box-agent.json"
    echo "connected to your panel as host \"$BOX\" -> $BACKEND"
fi

build_and_run

say "Firewall"
range=""
if [ -z "$ports" ]; then range="7777:7999"; echo "Players reach the servers on UDP 7777-7999 (the ports the panel gives new servers)"
else echo "Players reach the servers on UDP:$ports"; fi
if command -v ufw >/dev/null 2>&1 && ufw status 2>/dev/null | grep -q "Status: active"; then
    for p in $ports $range; do ufw allow "$p/udp" >/dev/null && echo "ufw: opened $p/udp"; done
else
    echo "Open those ports in your firewall and in your provider's firewall / router."
fi
cat <<EOF

Done.$([ -n "$range" ] && echo " Next, in the admin panel: Matchmaking > Add server for each mode you want.")

Useful commands:
  $RT logs -f $NAME                 supervisor and box agent output
  $RT restart $NAME                 restart everything
  sh $KIT/linux/install.sh update     after unpacking a newer kit here
  sh $KIT/linux/install.sh uninstall  stop and remove (your data stays in $DATA)
Server logs: $DATA/game/Rumbleverse/UserServer/Saved/Logs/   Settings: $WIN64/Config.<mode>.ini
Each game server needs about 2.7 GB of memory under Wine.
EOF
