#!/bin/sh
# Install a packaged plasma build into PREFIX (default /usr/local).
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

[ -x "$HERE/bin/plasma" ] || { echo "install.sh: bin/plasma missing" >&2; exit 1; }
install_file "$HERE/bin/plasma" "$PREFIX/bin/plasma" 755
if [ -x "$HERE/bin/plasma-full" ]; then
    install_file "$HERE/bin/plasma-full" "$PREFIX/bin/plasma-full" 755
fi
install_file "$HERE/share/applications/plasma.desktop" \
    "$PREFIX/share/applications/plasma.desktop" 644
install_file "$HERE/share/icons/hicolor/scalable/apps/plasma.svg" \
    "$PREFIX/share/icons/hicolor/scalable/apps/plasma.svg" 644
install_file "$HERE/share/man/man1/plasma.1" "$PREFIX/share/man/man1/plasma.1" 644
docdir="$PREFIX/share/doc/plasma"
for f in README.md LICENSE THIRD-PARTY-NOTICES.md CHANGELOG.md VERSION; do
    install_file "$HERE/share/doc/plasma/$f" "$docdir/$f" 644
done
if [ -d "$HERE/share/doc/plasma/licenses" ]; then
    for f in "$HERE/share/doc/plasma/licenses"/*; do
        install_file "$f" "$docdir/licenses/$(basename "$f")" 644
    done
fi
command -v update-desktop-database >/dev/null 2>&1 && \
    update-desktop-database "$DESTDIR$PREFIX/share/applications" >/dev/null 2>&1 || true
echo "installed plasma into ${DESTDIR}${PREFIX}"
