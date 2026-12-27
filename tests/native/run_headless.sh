#!/bin/sh
# Copyright 2026 Jabern
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# Run the native test suite, or another command, on a screen of its own with no desktop:
# headless mutter with Xwayland, a session bus with a notification service, no keyring, and
# Chromium's fake camera and microphone (a machine with none gets no permission requests).
#   WINE=/path/to/runtime/bin/wine tests/native/run_headless.sh [command...]
# The screen's image cannot be read and typed keys are lost there, so the rendering smoke test
# and the input test are skipped (WV2_HEADLESS).
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
[ $# -gt 0 ] || set -- sh "$HERE/run_all.sh"
if [ -z "${XDG_RUNTIME_DIR:-}" ] || [ ! -w "${XDG_RUNTIME_DIR:-/nonexistent}" ]; then
    XDG_RUNTIME_DIR=$(mktemp -d); chmod 700 "$XDG_RUNTIME_DIR"; export XDG_RUNTIME_DIR
fi
# A bus that starts no services: a second xdg-document-portal would take over the desktop's
# $XDG_RUNTIME_DIR/doc and remove it at the end, and then no Flatpak application starts.
BUS=$(mktemp)
cat > "$BUS" <<'BUS_EOF'
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:tmpdir=/tmp</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
BUS_EOF
INNER=$(mktemp)
cat > "$INNER" <<'INNER_EOF'
#!/bin/sh
# wait for Xwayland, start the notification service, run the command
i=0; until xdpyinfo >/dev/null 2>&1 || [ $i -ge 30 ]; do sleep 1; i=$((i + 1)); done
python3 -I "$WV2_HERE/notify_service.py" & np=$!
sleep 1
"$@"; rc=$?
kill $np 2>/dev/null
exit $rc
INNER_EOF
chmod +x "$INNER"
# Links that a test opens stay here: Wine gives them to xdg-open, which would open them in the
# browser on the user's own desktop. A stand-in, first in PATH, writes down the address instead.
OPENER=$(mktemp -d)
for name in xdg-open xdg-email; do
    printf '#!/bin/sh\nprintf "%%s\\n" "$*" >> "%s/opened-links.txt"\n' "$OPENER" > "$OPENER/$name"
    chmod +x "$OPENER/$name"
done
PATH="$OPENER:$PATH"; export PATH
set +e
setsid env -u DISPLAY -u WAYLAND_DISPLAY -u XAUTHORITY WV2_HERE="$HERE" WV2_HEADLESS=1 \
    WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS="--password-store=basic --use-fake-device-for-media-stream" \
    dbus-run-session --config-file="$BUS" -- mutter --wayland --headless --virtual-monitor "${WV2_SCREEN:-1920x1080}" \
    --wayland-display "wv2-test-$$" -- "$INNER" "$@" &
screen=$!
# Also when this script is stopped, by a time limit for example, the screen and the command end: they would
# stay, and use a processor. They are a process group of their own.
clean_up() {
    kill -TERM -- "-$screen" 2>/dev/null
    wait "$screen"
    # run_all.sh ends the test that runs, which is in a group of its own, and sets the prefix back
    i=0; while pgrep -x -s "$screen" sh >/dev/null && [ $i -lt 40 ]; do sleep 1; i=$((i + 1)); done
    # mutter may not end when it is told to, and uses a processor then
    i=0; while pgrep -s "$screen" >/dev/null && [ $i -lt 3 ]; do sleep 1; i=$((i + 1)); done
    pkill -KILL -s "$screen" 2>/dev/null
    rm -f "$INNER" "$BUS" "$OPENER/xdg-open" "$OPENER/xdg-email" "$OPENER/opened-links.txt"
    rmdir "$OPENER" 2>/dev/null
}
trap 'clean_up; exit 143' TERM INT HUP
wait "$screen"; rc=$?
trap - TERM INT HUP
if [ -s "$OPENER/opened-links.txt" ]; then
    echo "NOTE links the tests opened, kept from the desktop:"
    sort -u "$OPENER/opened-links.txt"
fi
clean_up
exit $rc
