#!/usr/bin/env bash
# Install the pinned Blood 0.0.23 compiler + std store under .toolchain/.
# No workspace packages are needed: bloodplayer only uses std and its own native host.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VER="0.0.23"
SHA9="f3fc22cb0"
REV="${VER}-${SHA9}"
DEST="$ROOT/.toolchain/blood-${REV}"
HOST="$(uname -sm)"
case "$HOST" in
  "Linux x86_64")
    ASSET="blood-${VER}-linux-x86_64.tar.gz"
    SHA256="22bc7b4896607dfc0d69dab91db54416b94367b81646e77d12054f682866ec9a"
    ;;
  "Linux aarch64")
    ASSET="blood-${VER}-linux-arm64.tar.gz"
    SHA256="d91624e00ac7560d213b17b6e0e44bd147710971a15a4fbd6985bf6efb506d7e"
    ;;
  *)
    echo "setup-toolchain: unsupported host $HOST (Linux x86_64/arm64 supported today)" >&2
    exit 1
    ;;
esac

if [[ -x "$DEST/bin/blood" && -s "$DEST/bin/std-store/sysroot.k2" ]]; then
  echo "setup-toolchain: Blood ${REV} already installed" >&2
  exit 0
fi

mkdir -p "$ROOT/.toolchain"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/bloodplayer-tc.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
URL="https://github.com/anomalyco/blood/releases/download/v${VER}/${ASSET}"
echo "setup-toolchain: downloading ${ASSET}..." >&2
if command -v curl >/dev/null 2>&1; then
  curl -fsSL -o "$TMP/$ASSET" "$URL"
else
  wget -qO "$TMP/$ASSET" "$URL"
fi
if command -v sha256sum >/dev/null 2>&1; then
  printf '%s  %s\n' "$SHA256" "$TMP/$ASSET" | sha256sum -c - >/dev/null
else
  printf '%s  %s\n' "$SHA256" "$TMP/$ASSET" | shasum -a 256 -c - >/dev/null
fi
mkdir -p "$TMP/stage/bin"
tar -xzf "$TMP/$ASSET" -C "$TMP/stage/bin"
chmod +x "$TMP/stage/bin/blood"
if [[ ! -x "$TMP/stage/bin/blood" || ! -s "$TMP/stage/bin/std-store/sysroot.k2" ]]; then
  echo "setup-toolchain: incomplete Blood archive" >&2
  exit 1
fi
rm -rf "$DEST"
mv "$TMP/stage" "$DEST"
echo "setup-toolchain: Blood ${REV} ready" >&2
