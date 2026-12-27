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
ART = Path(os.environ.get("WV2_ARTIFACTS") or HERE / "artifacts")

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


class XRect(ctypes.Structure):
    _fields_ = [("x", ctypes.c_short), ("y", ctypes.c_short),
                ("width", ctypes.c_ushort), ("height", ctypes.c_ushort)]


class XImage(ctypes.Structure):
    _fields_ = [("width", ctypes.c_int), ("height", ctypes.c_int), ("xoffset", ctypes.c_int),
                ("format", ctypes.c_int), ("data", ctypes.POINTER(ctypes.c_ubyte)),
                ("byte_order", ctypes.c_int), ("bitmap_unit", ctypes.c_int),
                ("bitmap_bit_order", ctypes.c_int), ("bitmap_pad", ctypes.c_int), ("depth", ctypes.c_int),
                ("bytes_per_line", ctypes.c_int), ("bits_per_pixel", ctypes.c_int)]


class X:
    def __init__(self):
        self.lib = ctypes.CDLL(ctypes.util.find_library("X11"))
        self.lib.XOpenDisplay.restype = ctypes.c_void_p
        self.lib.XQueryTree.argtypes = [ctypes.c_void_p, W, ctypes.POINTER(W), ctypes.POINTER(W),
                                        ctypes.POINTER(ctypes.POINTER(W)), ctypes.POINTER(ctypes.c_uint)]
        self.lib.XGetWindowAttributes.argtypes = [ctypes.c_void_p, W, ctypes.POINTER(Attr)]
        self.lib.XFree.argtypes = [ctypes.c_void_p]
        self.lib.XGetImage.restype = ctypes.POINTER(XImage)
        self.lib.XGetImage.argtypes = [ctypes.c_void_p, W, ctypes.c_int, ctypes.c_int, ctypes.c_uint,
                                       ctypes.c_uint, ctypes.c_ulong, ctypes.c_int]
        # a window gone between two requests is an answer, not an error
        self.handler = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)(lambda d, e: 0)
        self.lib.XSetErrorHandler(self.handler)
        self.dpy = self.lib.XOpenDisplay(None)
        name = ctypes.util.find_library("Xext")
        self.xext = ctypes.CDLL(name) if name else None
        if self.xext:
            self.xext.XShapeGetRectangles.restype = ctypes.POINTER(XRect)
            self.xext.XShapeGetRectangles.argtypes = [ctypes.c_void_p, W, ctypes.c_int,
                                                      ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int)]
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

    def shape_area(self, w, kind):
        """area of a window's shape (0 ShapeBounding, 1 ShapeClip, 2 ShapeInput); None without the Shape extension"""
        if not self.xext:
            return None
        n, order = ctypes.c_int(), ctypes.c_int()
        rects = self.xext.XShapeGetRectangles(self.dpy, w, kind, ctypes.byref(n), ctypes.byref(order))
        area = sum(rects[i].width * rects[i].height for i in range(n.value)) if rects else 0
        if rects:
            self.lib.XFree(rects)
        return area

    def center_pixel(self, w):
        """(r, g, b) in the middle of the window as it shows, or None"""
        a = Attr()
        if not self.lib.XGetWindowAttributes(self.dpy, w, ctypes.byref(a)) or a.map_state != 2:
            return None
        img = self.lib.XGetImage(self.dpy, w, a.width // 2, a.height // 2, 1, 1, ctypes.c_ulong(~0 & 0xffffffff), 2)
        if not img:
            return None
        im = img.contents
        px = None
        if im.bits_per_pixel == 32:
            b, g, r = im.data[0], im.data[1], im.data[2]
            px = (r, g, b)
        return px

    def paint_over(self, w):
        """Fill a window and those in it with grey, as an application's window around the page may"""
        self.lib.XCreateGC.restype = ctypes.c_void_p
        self.lib.XCreateGC.argtypes = [ctypes.c_void_p, W, ctypes.c_ulong, ctypes.c_void_p]
        self.lib.XSetForeground.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_ulong]
        self.lib.XSetSubwindowMode.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int]
        self.lib.XFillRectangle.argtypes = [ctypes.c_void_p, W, ctypes.c_void_p, ctypes.c_int, ctypes.c_int,
                                            ctypes.c_uint, ctypes.c_uint]
        self.lib.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.lib.XFreeGC.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        gc = self.lib.XCreateGC(self.dpy, w, 0, None)
        self.lib.XSetForeground(self.dpy, gc, 0xf5f5f5)
        self.lib.XSetSubwindowMode(self.dpy, gc, 1)  # IncludeInferiors
        self.lib.XFillRectangle(self.dpy, w, gc, 0, 0, 4000, 4000)
        self.lib.XFreeGC(self.dpy, gc)
        self.lib.XSync(self.dpy, 0)

    def draw_and_paint_over(self, w):
        """Paint over the page right after it drew itself"""
        browser = self.tree(w)[1]
        inner = self.tree(browser[0])[1] if browser else []
        g = self.geometry(inner[0]) if inner else None
        if not g:   # drawn without a GPU: Chromium has no window of its own
            self.paint_over(w)
            return bool(browser)
        fixes, damage = ctypes.CDLL("libXfixes.so.3"), ctypes.CDLL("libXdamage.so.1")
        a, b = ctypes.c_int(), ctypes.c_int()
        for lib, ext, major in ((fixes, "XFixes", 5), (damage, "XDamage", 1)):
            for f, last in (("QueryExtension", (0, 0)), ("QueryVersion", (major, 1))):
                a.value, b.value = last
                fn = getattr(lib, ext + f)
                fn.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p]
                fn(self.dpy, ctypes.byref(a), ctypes.byref(b))
        fixes.XFixesCreateRegion.restype = ctypes.c_ulong
        fixes.XFixesCreateRegion.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int]
        damage.XDamageAdd.argtypes = [ctypes.c_void_p, W, ctypes.c_ulong]
        rect = (ctypes.c_short * 4)(0, 0, g[2], g[3])
        region = fixes.XFixesCreateRegion(self.dpy, rect, 1)
        damage.XDamageAdd(self.dpy, inner[0], region)
        self.lib.XSync(self.dpy, 0)
        self.paint_over(w)
        return True

    def lose_picture(self, w):
        """What a restored window can be left with: Chromium's own window black, and then painted over.
        False if Chromium has no window of its own, without a GPU"""
        browser = self.tree(w)[1]
        inner = self.tree(browser[0])[1] if browser else []
        g = self.geometry(inner[0]) if inner else None
        if not g:
            return False
        self.paint_over(w)      # (declares the functions used here)
        time.sleep(1.5)
        for _ in range(3):      # a late frame of the page may come after it
            gc = self.lib.XCreateGC(self.dpy, inner[0], 0, None)
            self.lib.XSetForeground(self.dpy, gc, 0xff000000)
            self.lib.XFillRectangle(self.dpy, inner[0], gc, 0, 0, g[2], g[3])
            self.lib.XFreeGC(self.dpy, gc)
            self.lib.XSync(self.dpy, 0)
            time.sleep(0.8)
            self.was_black = self.center_pixel(w)
            if self.was_black == (0, 0, 0):
                break
        self.paint_over(w)
        return True

    def lose_picture_shown_again(self, w):
        """The page's window goes and comes, and what Chromium drew is lost just after that. Nothing is
        painted over it"""
        browser = self.tree(w)[1]
        inner = self.tree(browser[0])[1] if browser else []
        g = self.geometry(inner[0]) if inner else None
        if not g:
            return False
        for f in (self.lib.XUnmapWindow, self.lib.XMapWindow):
            f.argtypes = [ctypes.c_void_p, W]
        self.lib.XUnmapWindow(self.dpy, browser[0])
        self.lib.XSync(self.dpy, 0)
        time.sleep(0.3)
        self.lib.XMapWindow(self.dpy, browser[0])
        self.lib.XSync(self.dpy, 0)
        time.sleep(0.15)
        gc = self.lib.XCreateGC(self.dpy, inner[0], 0, None)
        self.lib.XSetForeground(self.dpy, gc, 0xff000000)
        self.lib.XFillRectangle(self.dpy, inner[0], gc, 0, 0, g[2], g[3])
        self.lib.XFreeGC(self.dpy, gc)
        self.lib.XSync(self.dpy, 0)
        time.sleep(0.03)
        self.was_black = self.center_pixel(w)
        return True

    def geometry(self, w):
        a = Attr()
        if not self.lib.XGetWindowAttributes(self.dpy, w, ctypes.byref(a)):
            return None
        return (a.x, a.y, a.width, a.height)

    def mapped(self, w):
        a = Attr()
        return bool(self.lib.XGetWindowAttributes(self.dpy, w, ctypes.byref(a))) and a.map_state != 0

    def event_masks(self, w):
        a = Attr()
        return a.all_event_masks if self.lib.XGetWindowAttributes(self.dpy, w, ctypes.byref(a)) else 0

    def dump(self, child, top):
        """how the windows are when the page does not show"""
        for w in [child] + (self.ancestors(child) or []):
            a = Attr()
            if self.lib.XGetWindowAttributes(self.dpy, w, ctypes.byref(a)):
                print(f"  up {w:x}{' (top)' if w == top else ''} {a.width}x{a.height}+{a.x}+{a.y} map {a.map_state}")
        todo = [(child, 0)]
        while todo:
            w, depth = todo.pop()
            a = Attr()
            if not self.lib.XGetWindowAttributes(self.dpy, w, ctypes.byref(a)):
                continue
            print(f"  {'  ' * depth}in {w:x} {a.width}x{a.height}+{a.x}+{a.y} map {a.map_state} "
                  f"clip area {self.shape_area(w, 1)} pixel {self.center_pixel(w)}")
            todo += [(c, depth + 1) for c in self.tree(w)[1]]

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
            # the pixels of the program, which is not DPI aware, are larger than the screen's at 150 %
            scale = ids.get("percent", 100) / 100
            up = x.ancestors(child) if child else None
            check(up is not None and top in up, f"{name}: the WebView's X window is in its top-level window",
                  line)
            # (a busy window manager shows a new window late)
            until = time.time() + 1.7
            while child and not x.viewable(child) and time.time() < until:
                time.sleep(0.05)
            check(child and x.viewable(child), f"{name}: the WebView's X window is shown", f"{line} ancestors {up}")
            # a neighbour's X window has the size its window has
            nb = ids.get("neighbour", 0)
            if nb:
                g = x.geometry(nb)
                check(g is not None and (g[2], g[3]) == (int(ids.get("nw") * scale + 0.5), int(ids.get("nh") * scale + 0.5)),
                      f"{name}: a neighbour's X window has its window's size",
                      f"X {g} window {ids.get('nw')}x{ids.get('nh')}")
            # a layered child moved inside its parents is not cut by the shape of its surface
            sh = ids.get("shaped", 0)
            if sh:
                g = x.geometry(sh)
                full = g[2] * g[3] if g else -1
                for kind, what in ((0, "bounding"), (1, "clip")):
                    area = x.shape_area(sh, kind)
                    check(area is None or area == full, f"{name}: a layered child is not cut by its {what} shape",
                          f"{what} area {area} of {full}")
            # an application paints its windows over a page that does not change, as after a restore
            # and the page shows in it (green)
            # it may still be black: a moved page is drawn a moment later
            # (the test goes on 2.5 s after it wrote the line, which is read up to 0.3 s later)
            def shows(seconds):
                end = time.time() + seconds
                while True:
                    px = x.center_pixel(child) if child else None
                    green = px is not None and px[1] > 200 and px[0] < 80 and px[2] < 80
                    if green or not child or time.time() > end:
                        return green, px
                    time.sleep(0.02)
            if child:
                x.paint_over(child)
            green, px = shows(max(1.4, until - time.time()))
            check(green,
                  f"{name}: the page shows in the WebView's X window", f"pixel {px}")
            if child and not green:
                x.dump(child, top)
            if green and name in ("start", "restore_pane"):
                time.sleep(0.45)   # until the host has finished with the first one
                painted = x.draw_and_paint_over(child)
                green, px = shows(1.4)
                check(painted and green, f"{name}: the page shows again when painted over right after it drew",
                      f"painted {painted} pixel {px}")
            lost = green and name == "float" and x.lose_picture(child)
            if name == "float" and not lost:
                print("SKIP float: a lost picture, Chromium has no window of its own")
            if lost:
                check(x.was_black == (0, 0, 0), f"{name}: the page's picture is lost", f"pixel {x.was_black}")
                green, px = shows(2)
                check(green, f"{name}: the page is drawn again when its picture was lost", f"pixel {px}")
                x.lose_picture_shown_again(child)
                green, px = shows(2)
                check(x.was_black == (0, 0, 0) and green, f"{name}: the page is drawn again when it is back on the screen",
                      f"pixel {x.was_black}, then {px}")
            # mapped is not enough: its shapes must leave all of it (it is inside its parents here)
            g = x.geometry(child) if child else None
            full = g[2] * g[3] if g else -1
            for kind, what in ((0, "bounding"), (1, "clip")) if name in ("start", "put_ParentWindow_A", "redock_pane") else ():
                area = x.shape_area(child, kind) if child else 0
                check(area is None or area == full, f"{name}: the WebView's X window is not cut by its {what} shape",
                      f"{what} area {area} of {full}")
            # restored: as much of it shows, and takes clicks, as its 600x400 pane leaves
            for kind, what in ((1, "clip"), (2, "input")) if name == "restore_pane" else ():
                area = x.shape_area(child, kind) if child else 0
                want = int(600 * scale + 0.5) * int(400 * scale + 0.5)
                check(area is None or area == want, f"{name}: the WebView's {what} shape is back",
                      f"area {area} of {want}")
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
