#!/bin/sh
# Run the native WebView2 test suite under a built Wine runtime.
#   WINE=/path/to/wine-runtime/bin/wine WINEPREFIX=/tmp/wv2prefix tests/native/run_all.sh
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
WINE="${WINE:?set WINE to a Wine runtime's bin/wine}"
T="${WV2_TEST_TMP:-${TMPDIR:-/tmp}/wv2-tests}"
mkdir -p "$T"
WINEPREFIX="${WINEPREFIX:-$T/prefix}"
export WINEPREFIX DISPLAY="${DISPLAY:-:0}" WINEDEBUG="${WINEDEBUG:--all}"
unset WAYLAND_DISPLAY
ART="$HERE/artifacts"
mkdir -p "$ART"
sh "$HERE/build.sh"

if [ ! -f "$WINEPREFIX/system.reg" ]; then
    # without Mono and Gecko, whose install prompts would wait on a screen nobody watches
    WINEARCH=win64 WINEDLLOVERRIDES="mscoree,mshtml=" timeout 300 "$WINE" wineboot -u >/dev/null 2>&1 || true
    WINEPREFIX="$WINEPREFIX" timeout 60 "$(dirname "$WINE")/wineserver" -w 2>/dev/null || true
fi

# WV2_HEADLESS: a screen with no desktop, whose image cannot be read and which loses typed
# keys, so the two tests that need those are skipped
if [ -n "${WV2_HEADLESS:-}" ]; then
    echo "== rendering smoke test and input test: skipped (WV2_HEADLESS) =="
else
    echo "== rendering smoke test =="
    python3 "$HERE/verify_smoke.py" --wine "$WINE" --prefix "$WINEPREFIX" \
        --log "$ART/smoke.log" --shot "$ART/smoke.png" > "$ART/smoke.out" 2>&1 || true
    cat "$ART/smoke.out"
    if ! grep -q '^SMOKE_RESULT PASS$' "$ART/smoke.out"; then
        echo "RENDERING SMOKE TEST FAILED"
        exit 1
    fi
    echo "== input and resize test =="
    python3 "$HERE/verify_input.py" --wine "$WINE" --prefix "$WINEPREFIX" \
        --log "$ART/input.log" > "$ART/input.out" 2>&1 || true
    cat "$ART/input.out"
    if ! grep -q '^INPUT_RESULT PASS$' "$ART/input.out"; then
        echo "INPUT TEST FAILED"
        exit 1
    fi
fi

echo "== API test =="
set +e
timeout 60 "$WINE" "$HERE/build/test_api.exe" > "$ART/api.log" 2>&1
api_rc=$?
set -e
cat "$ART/api.log"
if [ "$api_rc" -ne 0 ] || ! grep -q 'TEST SUMMARY passes=.* failures=0' "$ART/api.log"; then
    echo "API TEST FAILED rc=$api_rc"
    exit 1
fi
# clear_profiles NAME: removes test profiles NAME* from the prefix's temp folder. A browser
# that is still exiting may write into one meanwhile: try again, and go on if it stays.
clear_profiles() {
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        rm -rf "$WINEPREFIX"/drive_c/users/*/AppData/Local/Temp/"$1"* 2>/dev/null && return 0
        sleep 1
    done
    echo "warning: could not remove the old $1 profiles"
}
run_test() {  # run_test EXE LOG PATTERN [SECONDS [ARGUMENT]]: a test that prints a summary line
    clear_profiles wv2_perm_  # a new profile
    set +e
    timeout "${4:-150}" "$WINE" "$1" ${5:+"$5"} > "$2" 2>&1
    rc=$?
    set -e
    grep -E '^FAIL|SUMMARY' "$2"
    if [ "$rc" -ne 0 ] || ! grep -q "$3 passes=.* failures=0" "$2"; then
        echo "$1 FAILED rc=$rc"
        exit 1
    fi
}
echo "== environment options and profile test =="
run_test "$HERE/build/test_options.exe" "$ART/options.log" 'OPTIONS TEST SUMMARY'
echo "== permission request test =="
run_test "$HERE/build/test_permissions.exe" "$ART/permissions.log" 'PERMISSION TEST SUMMARY'
if [ -f "$HERE/build/test_newapi.exe" ]; then
    echo "== newer SDK interfaces test =="
    run_test "$HERE/build/test_newapi.exe" "$ART/newapi.log" 'NEWAPI TEST SUMMARY' 400
fi
if [ -d "$HERE/build/x86" ]; then
    echo "== 32-bit API, options and permission tests =="
    run_test "$HERE/build/x86/test_api.exe" "$ART/api32.log" 'TEST SUMMARY'
    run_test "$HERE/build/x86/test_options.exe" "$ART/options32.log" 'OPTIONS TEST SUMMARY'
    run_test "$HERE/build/x86/test_permissions.exe" "$ART/permissions32.log" 'PERMISSION TEST SUMMARY'
fi
echo "== extended API test =="
# a new profile: Wine reuses process ids, and with them the test's profile folder
clear_profiles wv2_ext_test_
set +e
rm -f "$ART/extended-host.log" "$ART"/behavior-host.log* "$ART/notify-signals.log" "$ART/action-click.log" "$ART/context-menu-click.log" $T/action-click-trigger $T/context-menu-click-trigger
python3 "$HERE/notify_signal_helper.py" "$ART/extended-host.log" > "$ART/notify-signals.log" 2>&1 &
notify_helper=$!
python3 "$HERE/action_click_helper.py" "$ART/extended-host.log" $T/action-click-trigger > "$ART/action-click.log" 2>&1 &
action_helper=$!
python3 "$HERE/context_menu_click_helper.py" "$ART/extended-host.log" $T/context-menu-click-trigger > "$ART/context-menu-click.log" 2>&1 &
context_menu_helper=$!
python3 "$HERE/http_proxy_server.py" > "$ART/proxy-server.log" 2>&1 &
proxy_server=$!
WV2_TEST_ACTION_TRIGGER=$T/action-click-trigger WV2_TEST_ACTION_LOG="$ART/action-click.log" WV2_TEST_CONTEXT_MENU_TRIGGER=$T/context-menu-click-trigger WV2HOST_LOG="$ART/extended-host.log" timeout 200 "$WINE" "$HERE/build/test_extended.exe" > "$ART/extended.log" 2>&1
ext_rc=$?
kill "$notify_helper" "$action_helper" "$context_menu_helper" "$proxy_server" 2>/dev/null || true
wait "$notify_helper" 2>/dev/null || true
wait "$action_helper" 2>/dev/null || true
wait "$context_menu_helper" 2>/dev/null || true
wait "$proxy_server" 2>/dev/null || true
set -e
cat "$ART/extended.log"
if [ "$ext_rc" -ne 0 ] || ! grep -q 'EXTENDED TEST SUMMARY passes=.* failures=0' "$ART/extended.log"; then
    echo "EXTENDED API TEST FAILED rc=$ext_rc"
    exit 1
fi
echo "== behaviour test =="
clear_profiles wv2_behavior_test_
WV2HOST_LOG="$ART/behavior-host.log"
export WV2HOST_LOG
run_test "$HERE/build/test_behavior.exe" "$ART/behavior.log" 'BEHAVIOR TEST SUMMARY' 600
unset WV2HOST_LOG
echo "== cancelled iframes, the request ends before the answer is handled =="
clear_profiles wv2_behavior_test_
WV2HOST_TEST_CANCEL_MS=200
export WV2HOST_TEST_CANCEL_MS
run_test "$HERE/build/test_behavior.exe" "$ART/behavior-cancel.log" 'BEHAVIOR TEST SUMMARY' 100 frame_navigation_pairs
unset WV2HOST_TEST_CANCEL_MS
echo "== display scaling =="
# Wine's scale is a setting of the prefix, which a program reads when it starts
desktop='HKCU\Control Panel\Desktop'
old_dpi=$("$WINE" reg query "$desktop" /v LogPixels 2>/dev/null | tr -d '\r' | sed -n 's/.*REG_DWORD *//p')
restore_dpi() {
    if [ -n "$old_dpi" ]; then "$WINE" reg add "$desktop" /v LogPixels /t REG_DWORD /d "$old_dpi" /f
    else "$WINE" reg delete "$desktop" /v LogPixels /f; fi >/dev/null 2>&1 || true
}
trap restore_dpi EXIT
for percent in 100 125 150 200; do
    "$WINE" reg add "$desktop" /v LogPixels /t REG_DWORD /d $((96 * percent / 100)) /f >/dev/null 2>&1
    # its monitors are asked for their scale once, when the prefix starts
    timeout 60 "$(dirname "$WINE")/wineserver" -w 2>/dev/null || true
    for aware in "" 1; do
        echo "$percent %, ${aware:+DPI aware}${aware:-not DPI aware}" | sed 's/aware1/aware/'
        clear_profiles wv2_behavior_test_
        name="$ART/scale-$percent${aware:+-aware}"
        WV2_TEST_SCALE=$percent; export WV2_TEST_SCALE
        if [ -n "$aware" ]; then WV2_TEST_AWARE=1; export WV2_TEST_AWARE; fi
        WV2HOST_LOG="$name-host.log"; export WV2HOST_LOG
        run_test "$HERE/build/test_behavior.exe" "$name.log" 'BEHAVIOR TEST SUMMARY' 100 scale
        if [ -z "$aware" ] && [ "$percent" != 100 ]; then
            for t in mouse_position context_menu_items click_opens_list; do
                run_test "$HERE/build/test_behavior.exe" "$name-$t.log" 'BEHAVIOR TEST SUMMARY' 100 $t
            done
        fi
        unset WV2_TEST_SCALE WV2_TEST_AWARE WV2HOST_LOG
        if grep -q set_scale "$name-host.log"; then
            echo "FAIL a page was drawn at another scale although Wine's did not change"; exit 1
        fi
    done
done
if [ -n "${WV2_HEADLESS:-}" ]; then for change in "96 144 -" "96 144 monitor" "144 96 system"; do
    # shellcheck disable=SC2086
    set -- $change
    echo "from $1 to $2 DPI, aware of: $3"
    "$WINE" reg add "$desktop" /v LogPixels /t REG_DWORD /d "$1" /f >/dev/null 2>&1
    timeout 60 "$(dirname "$WINE")/wineserver" -w 2>/dev/null || true
    clear_profiles wv2_behavior_test_
    name="$ART/scale-change-$1-$2-$3"
    WV2_TEST_SCALE_CHANGE=$2; WV2HOST_LOG="$name-host.log"; export WV2_TEST_SCALE_CHANGE WV2HOST_LOG
    if [ "$3" != - ]; then WV2_TEST_AWARE=$3; export WV2_TEST_AWARE; fi
    run_test "$HERE/build/test_behavior.exe" "$name.log" 'BEHAVIOR TEST SUMMARY' 100 scale_change
    unset WV2_TEST_SCALE_CHANGE WV2_TEST_AWARE WV2HOST_LOG
done; else echo "SKIP a scale that changes: not on a hidden screen"; fi
restore_dpi
trap - EXIT
timeout 60 "$(dirname "$WINE")/wineserver" -w 2>/dev/null || true
echo "== several applications on one user data folder =="
clear_profiles wv2_shared_folder_
# browsers that take 3 s to end, so that an application started again at once has to wait
WV2HOST_TEST_LEAVE_MS=3000
export WV2HOST_TEST_LEAVE_MS
run_test "$HERE/build/test_shared_folder.exe" "$ART/shared-folder.log" 'SHARED FOLDER TEST SUMMARY' 400
# with the applications closed, no browser may stay behind: a window nobody closes would keep it
gone=
unset WV2HOST_TEST_LEAVE_MS
for _ in $(seq 12); do
    pgrep -f 'wv2host.*wv2_shared_folder_' >/dev/null || { gone=1; break; }
    sleep 1
done
if [ -z "$gone" ]; then
    echo "SHARED FOLDER TEST FAILED: a browser stayed after its application closed"
    exit 1
fi
echo "== reparent and dock test =="
rm -f "$ART"/reparent*.log "$ART"/reparent*.out
# Chromium draws in another window with a GPU than without
for gpu in "" --disable-gpu; do
    clear_profiles wv2_behavior_test_
    echo "GPU: ${gpu:-as found}"
    WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS="${WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS:-} $gpu" \
        WV2HOST_LOG="$ART/reparent$gpu-host.log" python3 "$HERE/verify_reparent.py" --wine "$WINE" \
        --prefix "$WINEPREFIX" --log "$ART/reparent$gpu.log" > "$ART/reparent$gpu.out" 2>&1 || true
    grep -E '^FAIL|^SKIP|SUMMARY|^  test:' "$ART/reparent$gpu.out"
    if ! grep -q '^REPARENT_RESULT PASS$' "$ART/reparent$gpu.out"; then
        echo "REPARENT TEST FAILED"
        exit 1
    fi
done
echo "== TLS certificate metadata test =="
python3 "$HERE/verify_tls_cert.py" --wine "$WINE" --prefix "$WINEPREFIX" \
    --log "$ART/tls.log"
grep -q '^TLS_RESULT PASS$' "$ART/tls.out"
echo "ALL NATIVE WEBVIEW2 TESTS PASSED"
