#!/bin/sh
# Install a packaged bloodplayer build into PREFIX (default /usr/local).
set -eu
PREFIX="${PREFIX:-/usr/local}"
DESTDIR="${DESTDIR:-}"
HERE="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"

install_file() {
    src="$1"
    dest="$2"
    mode="${3:-644}"
    install -D -m "$mode" "$src" "$DESTDIR$dest"
}

[ -x "$HERE/bin/bloodplayer" ] || { echo "install.sh: bin/bloodplayer missing" >&2; exit 1; }
install_file "$HERE/bin/bloodplayer" "$PREFIX/bin/bloodplayer" 755
if [ -x "$HERE/bin/bloodplayer-full" ]; then
    install_file "$HERE/bin/bloodplayer-full" "$PREFIX/bin/bloodplayer-full" 755
fi
install_file "$HERE/share/applications/bloodplayer.desktop" \
    "$PREFIX/share/applications/bloodplayer.desktop" 644
install_file "$HERE/share/icons/hicolor/scalable/apps/bloodplayer.svg" \
    "$PREFIX/share/icons/hicolor/scalable/apps/bloodplayer.svg" 644
install_file "$HERE/share/man/man1/bloodplayer.1" "$PREFIX/share/man/man1/bloodplayer.1" 644
docdir="$PREFIX/share/doc/bloodplayer"
for f in README.md LICENSE THIRD-PARTY-NOTICES.md CHANGELOG.md VERSION; do
    install_file "$HERE/share/doc/bloodplayer/$f" "$docdir/$f" 644
done
if [ -d "$HERE/share/doc/bloodplayer/licenses" ]; then
    for f in "$HERE/share/doc/bloodplayer/licenses"/*; do
        install_file "$f" "$docdir/licenses/$(basename "$f")" 644
    done
fi
command -v update-desktop-database >/dev/null 2>&1 && \
    update-desktop-database "$DESTDIR$PREFIX/share/applications" >/dev/null 2>&1 || true
echo "installed bloodplayer into ${DESTDIR}${PREFIX}"
