#!/usr/bin/env python3
"""Wait for the extended test trigger file, then click the Optional Action button."""
import pathlib
import re
import subprocess
import sys
import time
import getpass, os, tempfile
TMP = os.environ.get("WV2_TEST_TMP", tempfile.gettempdir())  # logs and triggers
USER = getpass.getuser()  # the Wine prefix user is the Linux user

log = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else TMP + "/extended-host.log")
trigger = pathlib.Path(sys.argv[2] if len(sys.argv) > 2 else TMP + "/action-click-trigger")
deadline = time.time() + 180
while time.time() < deadline:
    if not trigger.exists():
        time.sleep(0.05)
        continue
    text = log.read_text(errors="ignore") if log.exists() else ""
    target = None
    for line in reversed(text.splitlines()):
        m = re.search(
            r"action_button .*?xid=(\d+) ext=([a-p]{32}) x=(\d+) y=(\d+) w=(\d+) h=(\d+) label=(.*)$",
            line,
        )
        if m and m.group(7).strip() in ("Optional Action", "Tab Action Title"):
            target = m
            break
    if not target:
        time.sleep(0.05)
        continue
    xid = target.group(1)
    x, y, w, h = (int(target.group(i)) for i in (3, 4, 5, 6))
    time.sleep(0.4)
    cx, cy = x + w // 2, y + h // 2
    result = subprocess.run(
        ["xdotool", "mousemove", "--window", xid, str(cx), str(cy), "click", "1"],
        capture_output=True, text=True,
    )
    ext_id = target.group(2)
    print(f"clicked action button xid={xid} ext={ext_id} at {cx},{cy} rc={result.returncode}", flush=True)
    if result.stderr.strip():
        print(result.stderr.strip(), flush=True)
    if result.returncode == 0:
        # Best-effort independent X11 geometry check of the opened popup window.
        popup_deadline = time.time() + 4
        popup_xid = None
        while time.time() < popup_deadline:
            popup_text = log.read_text(errors="ignore") if log.exists() else ""
            for line in reversed(popup_text.splitlines()):
                pm = re.search(r"action_popup_open .*?xid=(\d+) ext=([a-p]{32})", line)
                if pm and pm.group(2) == ext_id:
                    popup_xid = pm.group(1)
                    break
            if popup_xid:
                break
            time.sleep(0.05)
        if popup_xid:
            geom = subprocess.run(
                ["xdotool", "getwindowgeometry", "--shell", popup_xid],
                capture_output=True, text=True,
            )
            if geom.returncode == 0:
                fields = " ".join(geom.stdout.split())
                print(f"popup geometry xid={popup_xid} {fields}", flush=True)
            else:
                print(f"popup geometry xid={popup_xid} rc={geom.returncode} {geom.stderr.strip()}", flush=True)
        else:
            print("popup window was not observed in host log", flush=True)
    sys.exit(0 if result.returncode == 0 else 1)
print("timed out waiting for action trigger/button", flush=True)
sys.exit(1)
