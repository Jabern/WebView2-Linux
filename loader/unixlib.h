/*
 * Copyright 2026 Jabern
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef __WINE_WEBVIEW2LOADER_UNIXLIB_H
#define __WINE_WEBVIEW2LOADER_UNIXLIB_H

#include "wine/unixlib.h"

/* Start the browser engine process. */
struct host_start_params
{
    const char *cache_path;     /* Unix path of the user data folder */
    const char *drive_c;        /* Unix path of the prefix's C: drive */
    const char *host_args;      /* more host arguments, one per line, or NULL */
    UINT64 handle;              /* out: the connection */
    UINT pid;                   /* out: process id of the host */
};

/* Send one message, already encoded. */
struct host_send_params
{
    UINT64 handle;
    const void *data;
    UINT size;
};

/* Receive the size of the next message, then the message itself. */
struct host_recv_params
{
    UINT64 handle;
    void *data;                 /* NULL: only return the size of the next message */
                                /* a smaller size than that: the rest of the message is thrown away */
    UINT size;
};

struct host_close_params
{
    UINT64 handle;
};

/* Whether the browser engine is installed, and its version. */
struct host_version_params
{
    char *version;
    UINT size;
};

enum webview2loader_funcs
{
    unix_host_start,
    unix_host_send,
    unix_host_recv,
    unix_host_shutdown,
    unix_host_close,
    unix_host_version,
    unix_host_kill,
    unix_funcs_count,
};

#endif /* __WINE_WEBVIEW2LOADER_UNIXLIB_H */
