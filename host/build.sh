#!/bin/sh
# build.sh CEF_DIR OUT: build wv2host against a CEF binary distribution whose
# libcef_dll_wrapper was built in CEF_DIR/build
# Copyright 2026 Jabern
# SPDX-License-Identifier: LGPL-2.1-or-later
set -e
C=$(cd "$1" && pwd); OUT="${2:-wv2host}"
case "$OUT" in /*) ;; *) OUT="$PWD/$OUT" ;; esac
cd "$(dirname "$0")"
g++ -std=c++20 -O2 -Wall -DNDEBUG -DWRAPPING_CEF_SHARED -I"$C" -I. wv2host.cc -o "$OUT" \
    "$C/build/libcef_dll_wrapper/libcef_dll_wrapper.a" -L"$C/Release" -lcef -lX11 -lXdamage -lXfixes -Wl,-rpath,'$ORIGIN'
