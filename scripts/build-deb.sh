#!/bin/sh
# Packages only a genuinely built executable; no test shim is ever installed.
set -eu
umask 022
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
make fusepfs3 pfs3tool pfs3rw
command -v dpkg-shlibdeps >/dev/null
command -v dpkg-deb >/dev/null
mkdir -p dist
STAGE=$(mktemp -d "${TMPDIR:-/tmp}/fusepfs3-package-XXXXXX")
trap 'rm -rf "$STAGE"' EXIT HUP INT TERM
chmod 0755 "$STAGE"
make install-runtime DESTDIR="$STAGE"
DEPS=$(dpkg-shlibdeps -O -e./fusepfs3 -e./pfs3tool -e./pfs3rw -e./extras/pfs3check-0.15.0/build/pfs3check | sed -n 's/^shlibs:Depends=//p')
[ -n "$DEPS" ] || { echo 'Cannot determine runtime dependencies' >&2; exit 1; }
ARCH=$(dpkg --print-architecture)
. /etc/os-release
case "${UBUNTU_CODENAME:-${VERSION_CODENAME:-}}" in
    noble) GUI_DEPS="python3-gi, python3-gi-cairo, gir1.2-gtk-4.0"; SUFFIX="+ubuntu24.04" ;;
    trixie) GUI_DEPS="python3-gi, python3-gi-cairo, gir1.2-gtk-4.0"; SUFFIX="+debian13" ;;
    *) GUI_DEPS="python3-gi, python3-gi-cairo, gir1.2-gtk-4.0"; SUFFIX="" ;;
esac
VERSION="0.20.0~dev1-2${SUFFIX}"
mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<EOF
Package: fusepfs3
Version: $VERSION
Architecture: $ARCH
Maintainer: libPFS3 contributors <libpfs3@users.noreply.github.com>
Section: utils
Priority: optional
Depends: $DEPS, fuse3, python3, $GUI_DEPS
Description: AmiDisk Toolbox and experimental PFS3 image driver
 Read-only by default. Writable access is experimental for disposable
 or backed-up images. Includes pfs3tool and pfs3rw with explicit recovery.
EOF
OUT="dist/fusepfs3_${VERSION}_${ARCH}.deb"
dpkg-deb --root-owner-group --build "$STAGE" "$OUT"
printf 'Built locally: %s\n' "$OUT"

