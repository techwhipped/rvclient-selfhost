#!/bin/sh
# rVclient self-host, everything on one Linux machine: the backend, the game servers and the firewall.
#
#   curl -fsSL https://raw.githubusercontent.com/techwhipped/rvclient-selfhost/main/setup/install-linux.sh -o install.sh
#   sudo sh install.sh --game /path/to/your/Rumbleverse        (your game folder, or a zip of it)
#
# Options:
#   --game PATH       your own copy of Rumbleverse (asked for when missing)
#   --address IP      the address players reach this machine on (found by itself when missing)
#   --name NAME       your community's name (shown to players; default: asked, or "My Rumbleverse")
#   --modes LIST      game servers to add, as far as the memory allows (default solo,playground,custom;
#                     also duos, trios, squads)
#   --yes             no questions: defaults for everything
#   --source DIR|URL  this repository (default: the folder this script is in, else the newest on GitHub)
#   --kit ZIP|URL     the server kit (default: the newest release on GitHub)
# Run it again to update: your data, accounts and settings are kept.
set -eu

REPO=techwhipped/rvclient-selfhost
GAME="" NAME="" ADDRESS="" MODES="solo,playground,custom" YES=0 SOURCE="" KIT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --game) GAME=$2; shift ;;
        --address) ADDRESS=$2; shift ;;
        --name) NAME=$2; shift ;;
        --modes) MODES=$2; shift ;;
        --source) SOURCE=$2; shift ;;
        --kit) KIT=$2; shift ;;
        --yes|-y) YES=1 ;;
        -h|--help) sed -n '2,18p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

say() { printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
die() { printf '\033[1;31mERROR: %s\033[0m\n' "$*" >&2; exit 1; }
# Questions read the terminal, so they work when the script itself comes through a pipe.
ask() {   # ask VAR "question" "default"
    eval "cur=\${$1}"
    [ -n "$cur" ] && return 0
    if [ "$YES" = 1 ] || [ ! -r /dev/tty ]; then eval "$1=\$3"; return 0; fi
    printf '%s [%s]: ' "$2" "$3" > /dev/tty
    read -r ans < /dev/tty || ans=""
    [ -z "$ans" ] && ans=$3
    eval "$1=\$ans"
}

[ "$(id -u)" = 0 ] || die "run it with sudo"
command -v systemctl >/dev/null 2>&1 || die "this needs a Linux with systemd (Ubuntu, Debian, Fedora, ...)"
WORK=/opt/rvclient-selfhost
mkdir -p "$WORK"

say "rVclient self-host - setting up this machine"
echo "You need your own copy of Rumbleverse on this machine (the game folder, or a zip of it). Nothing from the game is downloaded."
ask GAME "Your game folder or game zip" ""
[ -n "$GAME" ] || die "no game given (--game /path/to/Rumbleverse)"
[ -f /opt/rvbackend/data/settings.json ] || ask NAME "Your community's name (letters, digits, spaces)" "My Rumbleverse"
[ -e "$GAME" ] || [ -f /opt/rvserver/game/Rumbleverse/Binaries/Win64/RumbleverseClient-Win64-Shipping.exe ] || die "$GAME does not exist"

# ---------------------------------------------------------------- what it needs
say "Installing what is missing (Node.js, Docker, unzip)"
if command -v apt-get >/dev/null 2>&1; then PM=apt
elif command -v dnf >/dev/null 2>&1; then PM=dnf
else PM=""; fi
pkg() {
    case "$PM" in
        apt) DEBIAN_FRONTEND=noninteractive NEEDRESTART_MODE=a apt-get install -y "$@" >/dev/null 2>&1 ;;
        dnf) dnf install -y "$@" >/dev/null 2>&1 ;;
        *) die "install $* yourself (no apt or dnf here), then run this again" ;;
    esac
}
[ "$PM" = apt ] && { apt-get update >/dev/null 2>&1 || true; }
for c in curl unzip; do command -v $c >/dev/null 2>&1 || pkg $c; done
node_major() { command -v node >/dev/null 2>&1 && node -p 'process.versions.node.split(".")[0]' 2>/dev/null || echo 0; }
if [ "$(node_major)" -lt 20 ]; then
    echo "Node.js 24 (from NodeSource)"
    case "$PM" in
        apt) curl -fsSL https://deb.nodesource.com/setup_24.x | bash - >/dev/null 2>&1 && pkg nodejs ;;
        dnf) curl -fsSL https://rpm.nodesource.com/setup_24.x | bash - >/dev/null 2>&1 && pkg nodejs ;;
        *) die "install Node.js 20 or newer yourself, then run this again" ;;
    esac
    [ "$(node_major)" -ge 20 ] || die "Node.js could not be installed - install Node.js 20 or newer yourself, then run this again"
fi
echo "Node.js $(node -v)"
if ! command -v docker >/dev/null 2>&1 && ! command -v podman >/dev/null 2>&1; then
    case "$PM" in apt) pkg docker.io ;; dnf) pkg podman ;; *) die "install Docker or Podman yourself, then run this again" ;; esac
fi
if command -v docker >/dev/null 2>&1; then
    systemctl enable --now docker >/dev/null 2>&1 || true
    docker info >/dev/null 2>&1 || { systemctl restart docker.socket docker >/dev/null 2>&1 || true; sleep 2; }
    docker info >/dev/null 2>&1 || die "Docker is installed but does not start - see: systemctl status docker"
    echo "Docker $(docker --version | cut -d' ' -f3 | tr -d ,)"
else echo "Podman $(podman --version | cut -d' ' -f3)"; fi

# ---------------------------------------------------------------- the files
fetch() {   # fetch URL FILE
    curl -fsSL --retry 3 -o "$2" "$1" || die "could not download $1"
}
HERE=$(cd "$(dirname "$0")" 2>/dev/null && pwd || echo "")
if [ -z "$SOURCE" ] && [ -n "$HERE" ] && [ -f "$HERE/../backend/server.mjs" ]; then SOURCE=$(cd "$HERE/.." && pwd); fi
if [ -z "$SOURCE" ]; then SOURCE="https://github.com/$REPO/archive/refs/heads/main.tar.gz"; fi
case "$SOURCE" in
    http*) say "Downloading rVclient self-host"
        rm -rf "$WORK/src"; mkdir -p "$WORK/src"; fetch "$SOURCE" "$WORK/src.tar.gz"
        tar -xzf "$WORK/src.tar.gz" -C "$WORK/src" --strip-components=1; rm -f "$WORK/src.tar.gz"; SRC="$WORK/src" ;;
    *) [ -f "$SOURCE/backend/server.mjs" ] || die "$SOURCE is not the rvclient-selfhost folder"; SRC=$SOURCE ;;
esac
if [ -z "$KIT" ]; then
    KIT=$(curl -fsSL "https://api.github.com/repos/$REPO/releases/latest" | grep -o '"browser_download_url": *"[^"]*rvclient-selfhost-server-[^"]*\.zip"' | head -n 1 | sed 's/.*"\(http[^"]*\)"/\1/')
    [ -n "$KIT" ] || die "could not find the server kit on github.com/$REPO/releases"
fi
say "Server kit"
rm -rf "$WORK/kit"; mkdir -p "$WORK/kit"
case "$KIT" in http*) fetch "$KIT" "$WORK/kit.zip"; KIT="$WORK/kit.zip" ;; esac
unzip -q -o "$KIT" -d "$WORK/kit"
KITDIR=$(dirname "$(find "$WORK/kit" -path '*/linux/install.sh' | head -n 1)")/..
[ -f "$KITDIR/linux/install.sh" ] || die "$KIT is not a server kit"
echo "$(cat "$KITDIR/VERSION" 2>/dev/null || echo '?')"

# ---------------------------------------------------------------- the backend
say "Backend"
sh "$SRC/backend/linux/install.sh" > "$WORK/backend-install.log" 2>&1 || { tail -n 20 "$WORK/backend-install.log"; die "the backend setup failed (log: $WORK/backend-install.log)"; }
echo "running as the service rvbackend"
DATA=/opt/rvbackend/data
HOSTINFO=$(node /opt/rvbackend/backend/setup.mjs host --data "$DATA" --name "$(hostname)" --community "$NAME") || die "could not add this machine as a host"
BOX=$(echo "$HOSTINFO" | sed -n 's/^BOX=//p'); KEY=$(echo "$HOSTINFO" | sed -n 's/^KEY=//p'); BACKEND=$(echo "$HOSTINFO" | sed -n 's/^BACKEND=//p')

# ---------------------------------------------------------------- the game servers
say "Game servers"
if [ -f /opt/rvserver/game/Rumbleverse/Binaries/Win64/RVSupervisor/ds-instances.json ]; then
    # Already set up: the newest kit, and this machine's new key.
    sh "$KITDIR/linux/install.sh" update > "$WORK/kit-install.log" 2>&1 || { tail -n 20 "$WORK/kit-install.log"; die "updating the server kit failed (log: $WORK/kit-install.log)"; }
    AGENT=/opt/rvserver/game/Rumbleverse/Binaries/Win64/RVBoxAgent/box-agent.json
    printf '{ "backend": "%s", "box": "%s", "key": "%s", "supervisorConfig": "../RVSupervisor/ds-instances.json", "serverDir": ".." }\n' "$BACKEND" "$BOX" "$KEY" > "$AGENT"
    chmod 600 "$AGENT"; (docker restart rvserver || podman restart rvserver) >/dev/null 2>&1 || true
else
    echo "Copying your game (about 15 GB - a few minutes)..."
    sh "$KITDIR/linux/install.sh" --game "$GAME" --backend "$BACKEND" --box "$BOX" --key "$KEY" --yes > "$WORK/kit-install.log" 2>&1 \
        || { tail -n 20 "$WORK/kit-install.log"; die "the server kit setup failed (log: $WORK/kit-install.log)"; }
fi
echo "running in the container rvserver"

# ---------------------------------------------------------------- the address players use
pub_iface=$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' | cut -d/ -f1 \
    | grep -Ev '^(10\.|192\.168\.|172\.(1[6-9]|2[0-9]|3[01])\.|100\.(6[4-9]|[7-9][0-9]|1[01][0-9]|12[0-7])\.|169\.254\.|25\.|26\.)' | head -n 1 || true)   # not a VPN (Tailscale, Hamachi, Radmin)
if [ -z "$ADDRESS" ] && [ -n "$pub_iface" ]; then ADDRESS=$pub_iface; fi   # a VPS: its own public address
if [ -z "$ADDRESS" ]; then
    lan=$(ip -4 -o addr show scope global 2>/dev/null | awk '{print $4}' | cut -d/ -f1 | grep -E '^192\.168\.' | grep -v '^192\.168\.56\.' | head -n 1 || true)   # not VirtualBox's host-only network
    pub=$(curl -fsS --max-time 5 https://api.ipify.org 2>/dev/null || true)
    echo "This machine is behind a router. Players on the internet use its public address $pub (forward the ports, see the end);"
    echo "players on your own network can use $lan."
    ask ADDRESS "Address for your players" "${pub:-$lan}"
fi
echo "Players connect to $ADDRESS"

say "Adding game servers ($MODES, as far as the memory allows)"
node /opt/rvbackend/backend/setup.mjs servers --data "$DATA" --ip "$ADDRESS" --modes "$MODES" | tee "$WORK/servers.txt" | grep -Ev '^(INVITE|ADDRESS|ADMIN)=' || true
INVITE=$(sed -n 's/^INVITE=//p' "$WORK/servers.txt")

# ---------------------------------------------------------------- firewall
if command -v firewall-cmd >/dev/null 2>&1 && firewall-cmd --state >/dev/null 2>&1; then
    firewall-cmd -q --permanent --add-port=9977/tcp --add-port=7778/tcp --add-port=7777-7999/udp && firewall-cmd -q --reload && echo "firewalld: opened the ports"
fi

say "Done"
cat <<END
Your community is running, and starts again by itself after a reboot.

  Admin page:   on this machine http://127.0.0.1:7790 - from your PC, first run
                ssh -L 7790:127.0.0.1:7790 $(logname 2>/dev/null || echo root)@$ADDRESS   then open http://127.0.0.1:7790
                The first visit asks you to create your admin login.
  Invite link:  $INVITE
                Players install the rVclient Self-Host launcher and open this link (or type $ADDRESS:9977).

  Open these ports in your hosting provider's firewall or your router:
                TCP 9977 and 7778 (backend), UDP 7777-7999 (game servers)

Logs: journalctl -u rvbackend -f  (backend)    docker logs -f rvserver  (game servers)
Update later: run this installer again - your data and settings stay.
END
