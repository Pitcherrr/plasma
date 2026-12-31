#!/usr/bin/env bash
# Build release artifacts under dist/:
#   bloodplayer-<ver>-src.tar.gz                   complete source tree (no generated vendor/toolchain)
#   bloodplayer-<ver>-linux-<arch>.tar.gz          core + full binaries, desktop/icon/man/docs + install.sh
#   SHA256SUMS                                     checksums for the tarballs
#
# Usage: scripts/package.sh [--no-build] [--source-only]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

NO_BUILD=0
SOURCE_ONLY=0
for arg in "$@"; do
  case "$arg" in
    --no-build) NO_BUILD=1 ;;
    --source-only) SOURCE_ONLY=1 ;;
    -h|--help)
      echo "usage: scripts/package.sh [--no-build] [--source-only]" >&2
      exit 0 ;;
    *) echo "package.sh: unknown option '$arg'" >&2; exit 2 ;;
  esac
done

VERSION="$(tr -d '[:space:]' < "$ROOT/VERSION")"
[[ -n "$VERSION" ]] || { echo "package.sh: VERSION is empty" >&2; exit 1; }
ARCH="$(uname -m)"
case "$ARCH" in
  x86_64|aarch64|arm64) ;;
  *) echo "package.sh: unsupported architecture '$ARCH'" >&2; exit 1 ;;
esac
DIST="$ROOT/dist"
STAGE="$DIST/.stage"
rm -rf "$STAGE"
mkdir -p "$STAGE"

if [[ $NO_BUILD == 0 ]]; then
  "$ROOT/scripts/bloodplayer" build
  if pkg-config --exists libavformat libavcodec libswscale libswresample libavutil 2>/dev/null; then
    "$ROOT/scripts/bloodplayer" build-full
  else
    echo "package.sh: system FFmpeg dev files missing; packaging core binary only" >&2
  fi
fi

if [[ -x "$ROOT/target/bloodplayer" ]]; then
  BINVER="$("$ROOT/target/bloodplayer" version)"
  [[ "$BINVER" == *"\"version\":\"$VERSION\""* ]] || {
    echo "package.sh: target/bloodplayer version does not match VERSION=$VERSION" >&2
    echo "$BINVER" >&2
    exit 1
  }
fi

# ---- source tarball ---------------------------------------------------------------
SRC_NAME="bloodplayer-$VERSION"
SRC_DIR="$STAGE/$SRC_NAME"
mkdir -p "$SRC_DIR"
for item in README.md LICENSE THIRD-PARTY-NOTICES.md CHANGELOG.md VERSION .gitignore \
            blood-lint.json workspace.blood src scripts tests docs skills packaging licenses .github; do
  [[ -e "$ROOT/$item" ]] && cp -a "$ROOT/$item" "$SRC_DIR/"
done
# Generated locally by scripts/setup-ffmpeg.sh / setup-toolchain.sh; never ship them.
rm -rf "$SRC_DIR/src/vendor/ffmpeg-min" "$SRC_DIR/src/vendor/ffnvcodec"
tar -C "$STAGE" -czf "$DIST/$SRC_NAME-src.tar.gz" "$SRC_NAME"

# ---- binary tarball ---------------------------------------------------------------
if [[ $SOURCE_ONLY == 0 ]]; then
  [[ -x "$ROOT/target/bloodplayer" ]] || {
    echo "package.sh: target/bloodplayer missing (run without --no-build or build first)" >&2
    exit 1
  }
  BIN_NAME="bloodplayer-$VERSION-linux-$ARCH"
  BIN_DIR="$STAGE/$BIN_NAME"
  mkdir -p "$BIN_DIR/bin" "$BIN_DIR/share/applications" \
           "$BIN_DIR/share/icons/hicolor/scalable/apps" "$BIN_DIR/share/man/man1" \
           "$BIN_DIR/share/doc/bloodplayer/licenses"
  cp "$ROOT/target/bloodplayer" "$BIN_DIR/bin/bloodplayer"
  if [[ -x "$ROOT/target/bloodplayer-full" ]]; then
    cp "$ROOT/target/bloodplayer-full" "$BIN_DIR/bin/bloodplayer-full"
  fi
  cp "$ROOT/packaging/bloodplayer.desktop" "$BIN_DIR/share/applications/"
  cp "$ROOT/packaging/bloodplayer.svg" "$BIN_DIR/share/icons/hicolor/scalable/apps/"
  cp "$ROOT/packaging/bloodplayer.1" "$BIN_DIR/share/man/man1/"
  cp "$ROOT/packaging/install.sh" "$BIN_DIR/install.sh"
  chmod +x "$BIN_DIR/install.sh" "$BIN_DIR/bin/bloodplayer"
  [[ -x "$BIN_DIR/bin/bloodplayer-full" ]] && chmod +x "$BIN_DIR/bin/bloodplayer-full"
  for doc in README.md LICENSE THIRD-PARTY-NOTICES.md CHANGELOG.md VERSION; do
    cp "$ROOT/$doc" "$BIN_DIR/share/doc/bloodplayer/"
  done
  cp "$ROOT"/licenses/* "$BIN_DIR/share/doc/bloodplayer/licenses/"
  tar -C "$STAGE" -czf "$DIST/$BIN_NAME.tar.gz" "$BIN_NAME"
fi

# ---- checksums --------------------------------------------------------------------
rm -rf "$STAGE"
(
  cd "$DIST"
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum ./*.tar.gz > SHA256SUMS
  else
    shasum -a 256 ./*.tar.gz > SHA256SUMS
  fi
)

echo "package.sh: wrote artifacts to $DIST" >&2
ls -lh "$DIST"/*.tar.gz "$DIST/SHA256SUMS" >&2
