#!/usr/bin/env python3
"""Run the native WebView2 smoke test under a built Wine runtime and verify
both the API callback log and the actual rendered pixels on screen."""
import argparse
import os
import re
import subprocess
import sys
import time
from pathlib import Path

from PIL import ImageGrab
import getpass, os, tempfile
TMP = os.environ.get("WV2_TEST_TMP", tempfile.gettempdir())  # logs and triggers
USER = getpass.getuser()  # the Wine prefix user is the Linux user


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--wine", required=True)
    ap.add_argument("--prefix", required=True)
    ap.add_argument("--exe", default=str(Path(__file__).resolve().parent / "build" / "test_smoke.exe"))
    ap.add_argument("--log", default=TMP + "/wv2-smoke.log")
    ap.add_argument("--shot", default=str(Path(__file__).resolve().parent / "artifacts" / "smoke.png"))
    args = ap.parse_args()

    Path(args.log).parent.mkdir(parents=True, exist_ok=True)
    Path(args.shot).parent.mkdir(parents=True, exist_ok=True)
    env = {**os.environ, "WINEPREFIX": args.prefix, "WINEDEBUG": "-all", "DISPLAY": os.environ.get("DISPLAY", ":0")}
    env.pop("WAYLAND_DISPLAY", None)
    logf = open(args.log, "wb")
    proc = subprocess.Popen([args.wine, args.exe], stdout=logf, stderr=subprocess.STDOUT, env=env)

    deadline = time.time() + 40
    seen_nav = False
    seen_title = False
    while time.time() < deadline:
        text = Path(args.log).read_text(errors="replace")
        if "EVENT NavigationCompleted success=1" in text:
            seen_nav = True
        if "title_seen=1" in text:
            seen_title = True
        if seen_nav and seen_title:
            break
        if proc.poll() is not None:
            break
        time.sleep(0.25)
    time.sleep(1.0)
    im = ImageGrab.grab()
    im.save(args.shot)

    pixels = im.convert("RGB")
    w, h = pixels.size
    counts = {"magenta": 0, "yellow": 0, "blue": 0}
    box = [w, h, 0, 0]
    data = pixels.load()
    for y in range(h):
        for x in range(w):
            r, g, b = data[x, y]
            hit = False
            if r > 240 and g < 25 and 150 < b < 190:
                counts["magenta"] += 1; hit = True
            elif r > 240 and g > 225 and b < 25:
                counts["yellow"] += 1; hit = True
            elif r < 25 and 35 < g < 70 and b > 185:
                counts["blue"] += 1; hit = True
            if hit:
                box[0] = min(box[0], x); box[1] = min(box[1], y)
                box[2] = max(box[2], x); box[3] = max(box[3], y)
    if box[0] < box[2]:
        pad = 8
        crop = pixels.crop((max(0, box[0]-pad), max(0, box[1]-pad), min(w, box[2]+pad), min(h, box[3]+pad)))
        crop.save(Path(args.shot).with_name("smoke-crop.png"))

    try:
        proc.wait(timeout=15)
    except subprocess.TimeoutExpired:
        proc.terminate()
    text = Path(args.log).read_text(errors="replace")
    print(text)
    print("pixel counts:", counts, "bbox:", box, "screenshot:", args.shot)
    ok = (seen_nav and seen_title and counts["magenta"] > 5000 and
          counts["yellow"] > 2000 and counts["blue"] > 500)
    print("SMOKE_RESULT", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
