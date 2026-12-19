#!/usr/bin/env python3
"""Run the input/resize test under Wine and drive the native CEF window with xdotool."""
import argparse, os, re, subprocess, sys, time
from pathlib import Path
import getpass, os, tempfile
TMP = os.environ.get("WV2_TEST_TMP", tempfile.gettempdir())  # logs and triggers
USER = getpass.getuser()  # the Wine prefix user is the Linux user

def xdo(*args):
    return subprocess.run(["xdotool", *args], capture_output=True, text=True, env={**os.environ, "DISPLAY": os.environ.get("DISPLAY", ":0")})

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wine", required=True)
    ap.add_argument("--prefix", required=True)
    ap.add_argument("--log", default=TMP + "/wv2-input.log")
    args = ap.parse_args()
    env = {**os.environ, "WINEPREFIX": args.prefix, "WINEDEBUG": "-all", "DISPLAY": os.environ.get("DISPLAY", ":0")}
    env.pop("WAYLAND_DISPLAY", None)
    exe = Path(__file__).resolve().parent / "build" / "test_input.exe"
    logf = open(args.log, "wb")
    proc = subprocess.Popen([args.wine, str(exe)], stdout=logf, stderr=subprocess.STDOUT, env=env)
    logp = Path(args.log)

    def text(): return logp.read_text(errors="replace")
    def wait_for(pat, timeout=20):
        end = time.time() + timeout
        while time.time() < end:
            if re.search(pat, text()): return True
            if proc.poll() is not None: return False
            time.sleep(0.2)
        return False

    if not wait_for(r"INPUT_MSG EVT\|ready:", 25):
        print(text()); proc.terminate(); return 1
    time.sleep(0.8)
    ids = xdo("search", "--onlyvisible", "--name", "WV2 Input Test").stdout.split()
    if not ids:
        print("no window id; log:\n" + text()); proc.terminate(); return 1
    wid = ids[-1]
    geo = xdo("getwindowgeometry", "--shell", wid).stdout
    vals = dict(re.findall(r"^(\w+)=(-?\d+)$", geo, re.M))
    x, y = int(vals["X"]), int(vals["Y"])
    print(f"window {wid} at {x},{y} size {vals['WIDTH']}x{vals['HEIGHT']}")
    # click in the input field (page-relative 120,65)
    xdo("mousemove", "--sync", str(x + 120), str(y + 65))
    xdo("click", "1")
    time.sleep(0.4)
    xdo("type", "--delay", "90", "hello")
    ok_input = wait_for(r"EVT\|input:hello", 6)
    ok_key = re.search(r"EVT\|key:", text()) is not None
    ok_resize = wait_for(r"EVT\|resize:960x720", 8)
    time.sleep(0.3)
    subprocess.run(["timeout", "20", "true"], check=False)
    proc.terminate()
    try: proc.wait(timeout=5)
    except subprocess.TimeoutExpired: proc.kill()
    out = text()
    print(out)
    down = re.search(r"EVT\|down:\d+,\d+", out) is not None
    print("checks:", {"down": down, "input": ok_input, "key": ok_key, "resize": ok_resize})
    ok = down and ok_input and ok_key and ok_resize
    print("INPUT_RESULT", "PASS" if ok else "FAIL")
    return 0 if ok else 1

if __name__ == "__main__":
    sys.exit(main())
