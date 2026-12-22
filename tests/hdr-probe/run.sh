#!/bin/sh
# Build and run the diagnostic independently of the compositor/Skia.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build=$(mktemp -d "${TMPDIR:-/tmp}/cutefish-hdr-probe.XXXXXX")
trap 'rm -f "$build"/xdg-shell.h "$build"/xdg-shell.c "$build"/xdg-shell.o "$build"/wp-color.h "$build"/wp-color.c "$build"/wp-color.o "$build"/hdr-probe; rmdir "$build"' EXIT
protocols=${WAYLAND_PROTOCOLS_DIR:-$(pkg-config --variable=pkgdatadir wayland-protocols)}
scanner=${WAYLAND_SCANNER:-wayland-scanner}
xdg=$protocols/stable/xdg-shell/xdg-shell.xml
color=$protocols/staging/color-management/color-management-v1.xml
if [ ! -r "$xdg" ] || [ ! -r "$color" ]; then
    echo "Need wayland-protocols with staging/color-management/color-management-v1.xml, or set WAYLAND_PROTOCOLS_DIR." >&2
    exit 1
fi
for protocol in xdg-shell wp-color; do
    case "$protocol" in
        xdg-shell) xml=$xdg ;;
        wp-color) xml=$color ;;
    esac
    "$scanner" client-header "$xml" "$build/$protocol.h"
    "$scanner" private-code "$xml" "$build/$protocol.c"
    "${CC:-cc}" -std=c11 $(pkg-config --cflags wayland-client) -c "$build/$protocol.c" -o "$build/$protocol.o"
done
"${CXX:-c++}" -std=c++20 -O2 -Wall -Wextra -Wpedantic -I"$build" \
    $(pkg-config --cflags wayland-client) "$here/probe.cpp" "$build/xdg-shell.o" "$build/wp-color.o" \
    $(pkg-config --libs wayland-client) -o "$build/hdr-probe"
"$build/hdr-probe" "$@"
