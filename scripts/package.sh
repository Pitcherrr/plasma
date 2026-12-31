#!/usr/bin/env bash
# Build release artifacts under dist/:
#   plasma-<ver>-src.tar.gz                   complete source tree (no generated vendor/toolchain)
#   plasma-<ver>-linux-<arch>.tar.gz          core + full binaries, desktop/icon/man/docs + install.sh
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
  "$ROOT/scripts/plasma" build
  if pkg-config --exists libavformat libavcodec libswscale libswresample libavutil 2>/dev/null; then
    "$ROOT/scripts/plasma" build-full
  else
    echo "package.sh: system FFmpeg dev files missing; packaging core binary only" >&2
  fi
fi

if [[ -x "$ROOT/target/plasma" ]]; then
  BINVER="$("$ROOT/target/plasma" version)"
  [[ "$BINVER" == *"\"version\":\"$VERSION\""* ]] || {
    echo "package.sh: target/plasma version does not match VERSION=$VERSION" >&2
    echo "$BINVER" >&2
    exit 1
  }
fi

# ---- source tarball ---------------------------------------------------------------
SRC_NAME="plasma-$VERSION"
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
  [[ -x "$ROOT/target/plasma" ]] || {
    echo "package.sh: target/plasma missing (run without --no-build or build first)" >&2
    exit 1
  }
  BIN_NAME="plasma-$VERSION-linux-$ARCH"
  BIN_DIR="$STAGE/$BIN_NAME"
  mkdir -p "$BIN_DIR/bin" "$BIN_DIR/share/applications" \
           "$BIN_DIR/share/icons/hicolor/scalable/apps" "$BIN_DIR/share/man/man1" \
           "$BIN_DIR/share/doc/plasma/licenses"
  cp "$ROOT/target/plasma" "$BIN_DIR/bin/plasma"
  if [[ -x "$ROOT/target/plasma-full" ]]; then
    cp "$ROOT/target/plasma-full" "$BIN_DIR/bin/plasma-full"
  fi
  cp "$ROOT/packaging/plasma.desktop" "$BIN_DIR/share/applications/"
  cp "$ROOT/packaging/plasma.svg" "$BIN_DIR/share/icons/hicolor/scalable/apps/"
  cp "$ROOT/packaging/plasma.1" "$BIN_DIR/share/man/man1/"
  cp "$ROOT/packaging/install.sh" "$BIN_DIR/install.sh"
  chmod +x "$BIN_DIR/install.sh" "$BIN_DIR/bin/plasma"
  [[ -x "$BIN_DIR/bin/plasma-full" ]] && chmod +x "$BIN_DIR/bin/plasma-full"
  for doc in README.md LICENSE THIRD-PARTY-NOTICES.md CHANGELOG.md VERSION; do
    cp "$ROOT/$doc" "$BIN_DIR/share/doc/plasma/"
  done
  cp "$ROOT"/licenses/* "$BIN_DIR/share/doc/plasma/licenses/"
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
