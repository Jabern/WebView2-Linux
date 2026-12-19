#!/usr/bin/env python3
"""Send synthetic desktop-notification ActionInvoked signals for the extended test."""
import pathlib
import re
import subprocess
import sys
import time
import getpass, os, tempfile
TMP = os.environ.get("WV2_TEST_TMP", tempfile.gettempdir())  # logs and triggers
USER = getpass.getuser()  # the Wine prefix user is the Linux user

log = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else TMP + "/extended-host.log")
deadline = time.time() + 90
while time.time() < deadline:
    try:
        text = log.read_text(errors="ignore")
    except FileNotFoundError:
        text = ""
    match = re.findall(r"notification_os_shown id=note2 os_id=(\d+)", text)
    if match:
        os_id = match[-1]
        time.sleep(0.3)
        for action in ("default", "btn1"):
            subprocess.run([
                "dbus-send", "--session", "--type=signal",
                "/org/freedesktop/Notifications",
                "org.freedesktop.Notifications.ActionInvoked",
                f"uint32:{os_id}", f"string:{action}",
            ], check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(0.1)
        print(f"sent ActionInvoked default+btn1 for note2 os_id={os_id}", flush=True)
        sys.exit(0)
    time.sleep(0.05)
print("timed out waiting for note2 notification", flush=True)
sys.exit(1)
