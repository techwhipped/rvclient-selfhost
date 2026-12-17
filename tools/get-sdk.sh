#!/bin/sh
# Downloads the ready-to-build game SDK into RVServer/SDK and RVGameClient/SDK (only needed to compile Client.dll or
# Server.dll yourself - the installers and releases need nothing).
#
#   sh tools/get-sdk.sh            (add --force to replace an SDK you already have)
#
# The file comes from this repository's GitHub releases and must match the SHA-256 in tools/sdk.sha256, or nothing is
# unpacked. Generated from the game's executable with CheatGear, our fixes (sdk-fixes.patch) already applied.
# Needs curl, unzip and sha256sum (or shasum).
set -eu
REPO=${RVCLIENT_SELFHOST_REPO:-techwhipped/rvclient-selfhost}
here=$(cd "$(dirname "$0")" && pwd); root=$(dirname "$here")
line=$(grep -E '^[0-9a-f]{64}[[:space:]]+[^[:space:]]+\.zip$' "$here/sdk.sha256" | head -n 1)
[ -n "$line" ] || { echo "tools/sdk.sha256 has no SDK entry" >&2; exit 1; }
hash=$(echo "$line" | awk '{print $1}'); name=$(echo "$line" | awk '{print $2}')
if [ "${1:-}" != "--force" ] && [ -f "$root/RVServer/SDK/BasicTypes_Package.h" ] && [ -f "$root/RVGameClient/SDK/BasicTypes_Package.h" ]; then
    echo "The SDK is already in RVServer/SDK and RVGameClient/SDK (use --force to replace it)."; exit 0
fi
for t in curl unzip; do command -v $t >/dev/null 2>&1 || { echo "Please install $t first." >&2; exit 1; }; done
url=$(curl -fsSL -H 'User-Agent: rvclient-selfhost-get-sdk' "https://api.github.com/repos/$REPO/releases?per_page=50" \
    | grep -o "\"browser_download_url\": *\"[^\"]*/$name\"" | head -n 1 | sed 's/.*"\(http[^"]*\)"/\1/')
[ -n "$url" ] || { echo "$name was not found in the releases of github.com/$REPO" >&2; exit 1; }
tmp=$(mktemp -d)
trap 'rm -rf "${tmp:?}"' EXIT
echo "Downloading $name ..."
curl -fsSL -o "$tmp/$name" "$url"
if command -v sha256sum >/dev/null 2>&1; then got=$(sha256sum "$tmp/$name" | awk '{print $1}'); else got=$(shasum -a 256 "$tmp/$name" | awk '{print $1}'); fi
[ "$got" = "$hash" ] || { echo "The download does not match tools/sdk.sha256 (got $got) - nothing was unpacked." >&2; exit 1; }
rm -rf "${root:?}/RVServer/SDK" "${root:?}/RVGameClient/SDK"
unzip -q -o "$tmp/$name" -d "$root"
echo "Done: $(ls "$root/RVServer/SDK" | wc -l) + $(ls "$root/RVGameClient/SDK" | wc -l) SDK files in RVServer/SDK and RVGameClient/SDK. Build as in BUILDING.md."
