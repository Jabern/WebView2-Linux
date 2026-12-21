#!/usr/bin/env python3
"""Run the behaviour test's reparent steps and check the X windows at each: the WebView's X
window sits in the X window of the window holding it, and the browser's own X window inside
it stays the same one, through put_ParentWindow, docking the holding window into another
window and floating it again."""
import argparse
import ctypes
import ctypes.util
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ART = HERE / "artifacts"

W = ctypes.c_ulong


class Attr(ctypes.Structure):
    _fields_ = [("x", ctypes.c_int), ("y", ctypes.c_int), ("width", ctypes.c_int), ("height", ctypes.c_int),
                ("border_width", ctypes.c_int), ("depth", ctypes.c_int), ("visual", ctypes.c_void_p),
                ("root", W), ("class_", ctypes.c_int), ("bit_gravity", ctypes.c_int),
                ("win_gravity", ctypes.c_int), ("backing_store", ctypes.c_int),
                ("backing_planes", ctypes.c_ulong), ("backing_pixel", ctypes.c_ulong),
                ("save_under", ctypes.c_int), ("colormap", W), ("map_installed", ctypes.c_int),
                ("map_state", ctypes.c_int), ("all_event_masks", ctypes.c_long),
                ("your_event_mask", ctypes.c_long), ("do_not_propagate_mask", ctypes.c_long),
                ("override_redirect", ctypes.c_int), ("screen", ctypes.c_void_p)]


class X:
    def __init__(self):
        self.lib = ctypes.CDLL(ctypes.util.find_library("X11"))
        self.lib.XOpenDisplay.restype = ctypes.c_void_p
        self.lib.XQueryTree.argtypes = [ctypes.c_void_p, W, ctypes.POINTER(W), ctypes.POINTER(W),
                                        ctypes.POINTER(ctypes.POINTER(W)), ctypes.POINTER(ctypes.c_uint)]
        self.lib.XGetWindowAttributes.argtypes = [ctypes.c_void_p, W, ctypes.POINTER(Attr)]
        self.lib.XFree.argtypes = [ctypes.c_void_p]
        # a window gone between two requests is an answer, not an error
        self.handler = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)(lambda d, e: 0)
        self.lib.XSetErrorHandler(self.handler)
        self.dpy = self.lib.XOpenDisplay(None)
        if not self.dpy:
            raise RuntimeError("no X display")

    def tree(self, w):
        root, parent, kids, n = W(), W(), ctypes.POINTER(W)(), ctypes.c_uint()
        if not self.lib.XQueryTree(self.dpy, w, ctypes.byref(root), ctypes.byref(parent),
                                   ctypes.byref(kids), ctypes.byref(n)):
            return None, []
        children = [kids[i] for i in range(n.value)]
        if kids:
            self.lib.XFree(kids)
        return parent.value, children

    def viewable(self, w):
        a = Attr()
        return bool(self.lib.XGetWindowAttributes(self.dpy, w, ctypes.byref(a))) and a.map_state == 2

    def mapped(self, w):
        a = Attr()
        return bool(self.lib.XGetWindowAttributes(self.dpy, w, ctypes.byref(a))) and a.map_state != 0

    def event_masks(self, w):
        a = Attr()
        return a.all_event_masks if self.lib.XGetWindowAttributes(self.dpy, w, ctypes.byref(a)) else 0

    def ancestors(self, w):
        out = []
        while w:
            parent, _ = self.tree(w)
            if parent is None:
                return None
            out.append(parent)
            w = parent
        return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--wine", required=True)
    ap.add_argument("--prefix", required=True)
    ap.add_argument("--exe", default=str(HERE / "build" / "test_behavior.exe"))
    ap.add_argument("--log", default=str(ART / "reparent.log"))
    args = ap.parse_args()
    Path(args.log).parent.mkdir(parents=True, exist_ok=True)

    x = X()
    steps = tempfile.NamedTemporaryFile(prefix="wv2_reparent_", suffix=".txt", delete=False)
    steps.close()
    os.unlink(steps.name)
    env = dict(os.environ, WINEPREFIX=args.prefix, WINEDEBUG=os.environ.get("WINEDEBUG", "-all"),
               WV2_REPARENT_FILE="Z:" + steps.name.replace("/", "\\"))
    log = open(args.log, "w")
    proc = subprocess.Popen([args.wine, args.exe, "reparent"], env=env, stdout=log, stderr=subprocess.STDOUT)

    passes = failures = 0

    def check(ok, what, detail=""):
        nonlocal passes, failures
        if ok:
            passes += 1
            print("PASS", what)
        else:
            failures += 1
            print("FAIL", what, detail)
        sys.stdout.flush()

    seen = 0
    browser = None
    deadline = time.time() + 150
    done = False
    while time.time() < deadline and not done:
        time.sleep(0.3)
        if not os.path.exists(steps.name):
            if proc.poll() is not None:
                break
            continue
        lines = open(steps.name, errors="replace").read().splitlines()
        for line in lines[seen:]:
            seen += 1
            if line == "done":
                done = True
                break
            name = line.split()[0]
            ids = {k: int(v, 16) for k, v in re.findall(r"(\w+)=([0-9a-f]+)", line)}
            child, top = ids.get("child", 0), ids.get("top", 0)
            up = x.ancestors(child) if child else None
            check(up is not None and top in up, f"{name}: the WebView's X window is in its top-level window",
                  line)
            check(child and x.viewable(child), f"{name}: the WebView's X window is shown", f"{line} ancestors {up}")
            # Wine selects key and button events on its top-level windows; watching it as a host
            # window instead would cut them to StructureNotify, and the window would stop answering
            wanted = 0x1 | 0x4  # KeyPressMask | ButtonPressMask
            check(top and x.event_masks(top) & wanted == wanted,
                  f"{name}: its top-level window still gets key and mouse events",
                  hex(x.event_masks(top)) if top else "")
            # a child window of another process: its X window survives docking and floating
            # (in the window the WebView started in, which put_ParentWindow leaves)
            foreign, ftop = ids.get("foreign", 0), ids.get("foreigntop", 0)
            fup = x.ancestors(foreign) if foreign else None
            # (mapped: whether its top-level window is shown is the window manager's business)
            check(foreign and fup is not None and ftop in fup and x.mapped(foreign),
                  f"{name}: another process's child window keeps its X window in the top-level window",
                  f"foreign {foreign:x} ancestors {fup} in {line}")
            _, inside = x.tree(child) if child else (None, [])
            if browser is None and inside:
                browser = inside[0]
            check(browser is not None and browser in inside and x.viewable(browser),
                  f"{name}: the browser's X window is still in it", f"browser {browser} children {inside}")
    if not done:
        check(False, "the test went through all its steps")
    try:
        proc.wait(timeout=60)
    except subprocess.TimeoutExpired:
        proc.kill()
    log.close()
    if os.path.exists(steps.name):
        os.unlink(steps.name)
    text = open(args.log, errors="replace").read()
    behaviour = re.search(r"BEHAVIOR TEST SUMMARY passes=(\d+) failures=(\d+)", text)
    check(behaviour is not None and behaviour.group(2) == "0", "the reparent steps pass in the WebView",
          behaviour.group(0) if behaviour else "no summary")
    for line in text.splitlines():
        if line.startswith("FAIL"):
            print("  test:", line)
    print(f"REPARENT SUMMARY passes={passes} failures={failures}")
    print("REPARENT_RESULT", "PASS" if not failures else "FAIL")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
