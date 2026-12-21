#!/bin/sh
# Install WebView2-Linux into a Wine installation, or remove it.
#
#   ./install.sh WINE_DIR             install
#   ./install.sh --force WINE_DIR     install into a Wine that does not look right
#   ./install.sh --uninstall WINE_DIR remove
#
# WINE_DIR is the Wine installation folder: the one holding bin/wine and lib/wine
# (for example /opt/wine or ~/.local/share/wine). Run it from the unpacked release
# archive. Wine needs the patches in wine-patches/ of the source repository, and the
# version the release was built for: the loader is built against that Wine.
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
UNINSTALL=0
FORCE=0
case "${1:-}" in
    --uninstall) UNINSTALL=1; shift ;;
    --force) FORCE=1; shift ;;
esac
case "${1:-}" in ""|-h|--help) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;; esac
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

# the Wine it goes into: the version the loader was built for, with the patches
refuse() {
    echo "error: $1" >&2
    [ "$FORCE" = 1 ] && { echo "installing anyway (--force)" >&2; return 0; }
    echo "run with --force to install anyway" >&2
    exit 1
}
WANT="$(cat "$HERE/lib/wine-webview2/wine-version" 2>/dev/null || true)"
HAVE="$("$WINE_DIR/bin/wine" --version 2>/dev/null || true)"
if [ -n "$WANT" ] && [ "$HAVE" != "$WANT" ]; then
    refuse "this release is built for $WANT, and $WINE_DIR is ${HAVE:-of an unknown version}"
fi
X11="$LIB/wine/x86_64-unix/winex11.so"
# the native child windows patch names this window property (UTF-16 in the driver)
if [ -f "$X11" ] && ! LC_ALL=C grep -q -a "_.w.i.n.e._.x.1.1._.n.a.t.i.v.e._.c.h.i.l.d" "$X11"; then
    refuse "$WINE_DIR has no patches from wine-patches/: the browser could not show in its windows"
fi

# everything is copied in under temporary names first, so a copy that fails (a full disk)
# leaves the old install as it was; only then does each take the place of the old one
STAGED=""
unstage() {
    rm -rf "$LIB/wine-webview2.new"
    for f in $STAGED; do rm -f "$LIB/$f.new"; done
    # stopped between the two moves of the browser folder: the old one goes back
    [ ! -d "$LIB/wine-webview2" ] && [ -d "$LIB/wine-webview2.old" ] && mv "$LIB/wine-webview2.old" "$LIB/wine-webview2"
    return 0
}
trap 'unstage' EXIT
trap 'exit 1' INT TERM HUP
rm -rf "$LIB/wine-webview2.new" "$LIB/wine-webview2.old"
cp -a "$HERE/lib/wine-webview2" "$LIB/wine-webview2.new"
chmod 755 "$LIB/wine-webview2.new/wv2host"
for f in $FILES; do
    [ -f "$HERE/lib/$f" ] || continue
    [ -d "$LIB/$(dirname "$f")" ] || { echo "skipping $f: this Wine has no $(dirname "$f")"; continue; }
    STAGED="$STAGED $f"
    install -m644 "$HERE/lib/$f" "$LIB/$f.new"
done
[ -d "$LIB/wine-webview2" ] && mv "$LIB/wine-webview2" "$LIB/wine-webview2.old"
mv "$LIB/wine-webview2.new" "$LIB/wine-webview2"
for f in $STAGED; do mv -f "$LIB/$f.new" "$LIB/$f"; done
STAGED=""
trap - EXIT
rm -rf "$LIB/wine-webview2.old"
echo "WebView2-Linux installed in $WINE_DIR"
