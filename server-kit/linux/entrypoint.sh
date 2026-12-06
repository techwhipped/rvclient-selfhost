#!/bin/sh
# Container start: prepare Wine once, then run the box agent (when set up) and the supervisor.
set -eu
WIN64=/data/game/Rumbleverse/Binaries/Win64

if [ ! -f "$WIN64/RumbleverseClient-Win64-Shipping.exe" ]; then
    echo "rvserver: no game in /data/game - run install.sh again" >&2
    exit 1
fi

if [ ! -f "$WINEPREFIX/system.reg" ]; then
    echo "rvserver: preparing Wine (first start only, takes a minute)..."
    wineboot -i >/dev/null 2>&1 || true
    wineserver -w || true
fi

if [ -f "$WIN64/RVBoxAgent/box-agent.json" ]; then
    ( cd "$WIN64/RVBoxAgent" && while true; do node box-agent.mjs; echo "rvserver: box agent stopped - starting it again in 10 s"; sleep 10; done ) &
fi

cd "$WIN64/RVSupervisor"
exec node rv-supervisor.mjs
