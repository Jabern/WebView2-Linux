#!/usr/bin/env python3
# Copyright 2026 Jabern
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# Take all mouse clicks for some seconds, as an application does that has a menu open.
#   grab_mouse.py SECONDS FILE    writes 0 to FILE when that worked
import ctypes
import sys
import time

x = ctypes.CDLL("libX11.so.6")
x.XOpenDisplay.restype = ctypes.c_void_p
x.XDefaultRootWindow.restype = ctypes.c_ulong
x.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
x.XGrabPointer.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_uint, ctypes.c_int,
                           ctypes.c_int, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong]
display = x.XOpenDisplay(None)
result = x.XGrabPointer(display, x.XDefaultRootWindow(display), 0, 4, 1, 1, 0, 0, 0)  # ButtonPressMask, async
with open(sys.argv[2], "w") as f:
    f.write("%d\n" % result)
time.sleep(float(sys.argv[1]))
