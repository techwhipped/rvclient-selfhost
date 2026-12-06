#!/bin/sh
# rVclient self-host backend for Linux (systemd): runs it as a service that starts at boot and comes back after a crash.
#
#   sudo sh backend/linux/install.sh                        install, or update after downloading a newer version
#   sudo sh backend/linux/install.sh uninstall [--purge]    stop and remove (--purge also deletes your data)
#
# The program goes to /opt/rvbackend, your data to /opt/rvbackend/data. An update keeps the data.
set -eu

SRC=$(cd "$(dirname "$0")/.." && pwd)
DIR=/opt/rvbackend
UNIT=/etc/systemd/system/rvbackend.service
say() { printf '\n== %s\n' "$*"; }
die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "run it with sudo"
command -v systemctl >/dev/null 2>&1 || die "this needs systemd - without it, run: node backend/server.mjs"

if [ "${1:-}" = uninstall ]; then
    systemctl disable --now rvbackend >/dev/null 2>&1 || true
    rm -f "$UNIT"; systemctl daemon-reload
    if [ "${2:-}" = --purge ]; then rm -rf "$DIR"; echo "removed, with your data"; else rm -rf "$DIR/backend"; echo "removed - your data stays in $DIR/data"; fi
    exit 0
fi

NODE=$(command -v node || true)
major=0; [ -z "$NODE" ] || major=$("$NODE" -p 'process.versions.node.split(".")[0]')
[ "$major" -ge 20 ] || die "Node.js 20 or newer is needed (found: $([ "$major" = 0 ] && echo none || echo "version $major")).
Ubuntu / Debian (their own package may be too old):
  curl -fsSL https://deb.nodesource.com/setup_24.x | sudo -E bash - && sudo apt install -y nodejs"

say "Backend -> $DIR"
id rvbackend >/dev/null 2>&1 || useradd --system --home-dir "$DIR" --shell /usr/sbin/nologin rvbackend
mkdir -p "$DIR/data"
rm -rf "$DIR/backend.new"; mkdir "$DIR/backend.new"
for f in admin defaults src linux manage.mjs server.mjs setup.mjs; do cp -R "$SRC/$f" "$DIR/backend.new/"; done
rm -rf "$DIR/backend"; mv "$DIR/backend.new" "$DIR/backend"
chown -R root:root "$DIR/backend"; chmod -R a+rX "$DIR/backend"
chown -R rvbackend: "$DIR/data"; chmod 700 "$DIR/data"

cat > "$UNIT" <<UNITEND
[Unit]
Description=rVclient self-host backend
After=network-online.target
Wants=network-online.target

[Service]
User=rvbackend
WorkingDirectory=$DIR
ExecStart=$NODE $DIR/backend/server.mjs --data $DIR/data
Restart=always
RestartSec=3
NoNewPrivileges=true

[Install]
WantedBy=multi-user.target
UNITEND
systemctl daemon-reload
systemctl enable rvbackend >/dev/null 2>&1
systemctl restart rvbackend
i=0
until "$NODE" -e 'fetch("http://127.0.0.1:"+JSON.parse(require("fs").readFileSync(process.argv[1])).gamePort+"/health").then(r=>process.exit(r.ok?0:1),()=>process.exit(1))' "$DIR/data/settings.json" 2>/dev/null; do
    i=$((i + 1)); [ "$i" -lt 20 ] || die "it didn't start - see: journalctl -u rvbackend -n 50"
    sleep 1
done
if command -v ufw >/dev/null 2>&1 && ufw status 2>/dev/null | grep -q "Status: active"; then
    ufw allow 9977/tcp >/dev/null; ufw allow 7778/tcp >/dev/null; echo "ufw: opened TCP 9977 and 7778"
fi
cat <<END

The backend is running, and starts by itself at boot.
Admin panel: http://127.0.0.1:7790 on this machine. From your own PC, first run:
    ssh -L 7790:127.0.0.1:7790 $(logname 2>/dev/null || echo you)@THIS-SERVER
Players connect on TCP 9977 and 7778: open both in your provider's firewall or router.
Logs: journalctl -u rvbackend -f      Restart: systemctl restart rvbackend
END
