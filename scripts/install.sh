#!/bin/sh
# Install WebView2-Linux into a Wine installation, or remove it.
#
#   ./install.sh WINE_DIR             install
#   ./install.sh --uninstall WINE_DIR remove
#
# WINE_DIR is the Wine installation folder: the one holding bin/wine and lib/wine
# (for example /opt/wine or ~/.local/share/wine). Run it from the unpacked release
# archive. Wine needs the patches in wine-patches/ of the source repository.
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
UNINSTALL=0
if [ "${1:-}" = "--uninstall" ]; then UNINSTALL=1; shift; fi
case "${1:-}" in ""|-h|--help) sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;; esac
WINE_DIR="$(cd "$1" && pwd)"
LIB="$WINE_DIR/lib"
[ -d "$LIB/wine" ] || LIB="$WINE_DIR/lib64"
[ -d "$LIB/wine" ] || { echo "error: no lib/wine in $WINE_DIR: not a Wine installation" >&2; exit 1; }

FILES="wine/x86_64-windows/webview2loader.dll wine/i386-windows/webview2loader.dll wine/x86_64-unix/webview2loader.so"

if [ "$UNINSTALL" = 1 ]; then
    for f in $FILES; do rm -f "$LIB/$f"; done
    rm -rf "$LIB/wine-webview2"
    echo "WebView2-Linux removed from $WINE_DIR"
    exit 0
fi

[ -f "$HERE/lib/wine-webview2/wv2host" ] || { echo "error: run this from the unpacked release archive" >&2; exit 1; }
for f in $FILES; do
    [ -f "$HERE/lib/$f" ] || continue
    [ -d "$LIB/$(dirname "$f")" ] || { echo "skipping $f: this Wine has no $(dirname "$f")"; continue; }
    install -m644 "$HERE/lib/$f" "$LIB/$f"
done
rm -rf "$LIB/wine-webview2"
cp -a "$HERE/lib/wine-webview2" "$LIB/wine-webview2"
chmod 755 "$LIB/wine-webview2/wv2host"
echo "WebView2-Linux installed in $WINE_DIR"
