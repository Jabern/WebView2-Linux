// Copyright 2026 Jabern
// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include <windows.h>

// The client area a test gives its view. A window manager may minimize a new window for a moment,
// and the client area is empty meanwhile: this is then the one the window has when restored.
static inline RECT client_area(HWND hwnd)
{
    RECT rect = {};
    if (!IsIconic(hwnd)) {
        GetClientRect(hwnd, &rect);
        return rect;
    }
    WINDOWPLACEMENT placement = {};
    placement.length = sizeof(placement);
    GetWindowPlacement(hwnd, &placement);
    RECT frame = {};
    AdjustWindowRectEx(&frame, GetWindowLongW(hwnd, GWL_STYLE) & ~WS_MINIMIZE, GetMenu(hwnd) != nullptr,
                       GetWindowLongW(hwnd, GWL_EXSTYLE));
    const RECT& normal = placement.rcNormalPosition;
    rect.right = normal.right - normal.left - (frame.right - frame.left);
    rect.bottom = normal.bottom - normal.top - (frame.bottom - frame.top);
    return rect;
}
