#!/usr/bin/env python3
"""External X11 click helper for the native context-menu overlay icon test."""
import pathlib
import re
import subprocess
import sys
import time
import getpass, os, tempfile
TMP = os.environ.get("WV2_TEST_TMP", tempfile.gettempdir())  # logs and triggers
USER = getpass.getuser()  # the Wine prefix user is the Linux user

log = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else TMP + "/extended-host.log")
trigger = pathlib.Path(sys.argv[2] if len(sys.argv) > 2 else TMP + "/context-menu-click-trigger")
deadline = time.time() + 200
last_line_index = {}

while time.time() < deadline:
    if not trigger.exists():
        time.sleep(0.03)
        continue
    try:
        label = trigger.read_text().strip()
    except OSError:
        label = ""
    if not label:  # created, and not written yet
        time.sleep(0.03)
        continue
    try:
        trigger.unlink()
    except OSError:
        pass
    target = None
    target_idx = -1
    wait_deadline = time.time() + 5
    while time.time() < wait_deadline:
        text = log.read_text(errors="ignore") if log.exists() else ""
        lines = text.splitlines()
        start = last_line_index.get(label, -1)
        for idx in range(len(lines) - 1, start, -1):
            m = re.search(
                r"context_menu_overlay_item xid=(\d+) .*? x=(\d+) y=(\d+) w=(\d+) h=(\d+) has_icon=(\d+) label=(.*)$",
                lines[idx],
            )
            if m and m.group(7).strip() == label:
                target = m
                target_idx = idx
                break
        if target:
            break
        time.sleep(0.05)
    if not target:
        print(f"timed out waiting for context menu item {label}", flush=True)
        continue
    last_line_index[label] = target_idx
    xid = target.group(1)
    x, y, w, h = (int(target.group(i)) for i in (2, 3, 4, 5))
    has_icon = int(target.group(6))
    cx, cy = x + w // 2, y + h // 2
    result = subprocess.run(
        ["xdotool", "mousemove", "--window", xid, str(cx), str(cy), "click", "1"],
        capture_output=True, text=True,
    )
    print(f"clicked context menu item xid={xid} label={label} has_icon={has_icon} at {cx},{cy} rc={result.returncode}", flush=True)
    if result.stderr.strip():
        print(result.stderr.strip(), flush=True)

print("context menu click helper timed out", flush=True)
sys.exit(1)
