/*
 * Starting and talking to wv2host, the native browser engine process
 *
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "wine/debug.h"

#include "unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

extern char **environ;

struct connection
{
    int fd;
    pid_t pid;
    UINT pending;   /* size of the message whose size was read */
};

/* The host is WINE_WEBVIEW2_HOST, or wine-webview2/wv2host next to Wine's lib/wine. */
static const char *host_path(void)
{
    static char path[PATH_MAX];
    const char *env = getenv( "WINE_WEBVIEW2_HOST" );
    Dl_info info;
    char *p;

    if (env && *env) return env;
    if (path[0]) return path;
    if (!dladdr( host_path, &info ) || !info.dli_fname) return NULL;
    snprintf( path, sizeof(path), "%s", info.dli_fname );
    /* .../lib/wine/x86_64-unix/webview2loader.so -> .../lib/wine-webview2/wv2host */
    for (int i = 0; i < 3 && (p = strrchr( path, '/' )); i++) *p = 0;
    if (strlen( path ) + 32 >= sizeof(path)) return NULL;
    strcat( path, "/wine-webview2/wv2host" );
    return path;
}

static NTSTATUS host_version( void *args )
{
    struct host_version_params *params = args;
    const char *path = host_path();
    char file[PATH_MAX], *p;
    FILE *f;

    if (!path || access( path, X_OK )) return STATUS_NOT_FOUND;
    snprintf( params->version, params->size, "156.0.0.0" );
    snprintf( file, sizeof(file), "%s", path );
    if ((p = strrchr( file, '/' )) && (size_t)(p - file) + 9 < sizeof(file))
    {
        strcpy( p + 1, "version" );
        if ((f = fopen( file, "r" )))
        {
            if (fgets( params->version, params->size, f ))
                params->version[strcspn( params->version, "\r\n" )] = 0;
            fclose( f );
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS host_start( void *args )
{
    struct host_start_params *params = args;
    const char *path = host_path();
    posix_spawn_file_actions_t actions;
    struct connection *conn;
    char fd_arg[32], *cache_arg, *drive_arg = NULL, *extra = NULL, **argv;
    int fds[2], argc = 0;
    size_t max_args = 8;
    pid_t pid;

    if (!path) return STATUS_NOT_FOUND;
    if (params->host_args && *params->host_args)
    {
        const char *p;
        if (!(extra = strdup( params->host_args ))) return STATUS_NO_MEMORY;
        for (p = extra; *p; p++) if (*p == '\n') max_args++;
        max_args++;
    }
    if (!(argv = calloc( max_args, sizeof(*argv) )))
    {
        free( extra );
        return STATUS_NO_MEMORY;
    }
    if (socketpair( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds ))
    {
        free( extra );
        free( argv );
        return STATUS_UNSUCCESSFUL;
    }
    if (!(cache_arg = malloc( strlen( params->cache_path ) + 16 )))
    {
        close( fds[0] );
        close( fds[1] );
        free( drive_arg );
        free( extra );
        free( argv );
        return STATUS_NO_MEMORY;
    }
    sprintf( cache_arg, "--cache-path=%s", params->cache_path );
    if (params->drive_c && *params->drive_c && (drive_arg = malloc( strlen( params->drive_c ) + 12 )))
        sprintf( drive_arg, "--drive-c=%s", params->drive_c );
    snprintf( fd_arg, sizeof(fd_arg), "--ipc-fd=3" );
    argv[argc++] = (char *)path;
    argv[argc++] = fd_arg;
    argv[argc++] = cache_arg;
    if (drive_arg) argv[argc++] = drive_arg;
    argv[argc++] = (char *)"--ozone-platform=x11";
    if (extra)
    {
        char *line, *save = NULL;
        for (line = strtok_r( extra, "\n", &save ); line; line = strtok_r( NULL, "\n", &save ))
            if (*line && (size_t)argc + 1 < max_args) argv[argc++] = line;
    }
    argv[argc] = NULL;

    /* fd 3 of the host is its end of the socket; dup2 clears close-on-exec */
    /* Wine launchers may preload native helpers (LD_PRELOAD, e.g. jemalloc)
     * into Windows processes; the native browser host must not inherit it. */
    {
        char **envp, **out;
        size_t count = 0, i;
        for (i = 0; environ[i]; i++)
            if (strncmp( environ[i], "LD_PRELOAD=", 11 )) count++;
        if (!(envp = calloc( count + 1, sizeof(*envp) )))
        {
            free( cache_arg );
            free( drive_arg );
            free( extra );
            free( argv );
            close( fds[0] );
            close( fds[1] );
            return STATUS_NO_MEMORY;
        }
        for (i = 0, out = envp; environ[i]; i++)
            if (strncmp( environ[i], "LD_PRELOAD=", 11 )) *out++ = environ[i];
        posix_spawn_file_actions_init( &actions );
        posix_spawn_file_actions_adddup2( &actions, fds[1], 3 );
        errno = posix_spawn( &pid, path, &actions, NULL, argv, envp );
        posix_spawn_file_actions_destroy( &actions );
        free( envp );
    }
    free( cache_arg );
    free( drive_arg );
    free( extra );
    free( argv );
    close( fds[1] );
    if (errno)
    {
        ERR( "failed to start %s: %s\n", path, strerror( errno ) );
        close( fds[0] );
        return STATUS_NOT_FOUND;
    }
    TRACE( "started %s, pid %d\n", path, pid );

    if (!(conn = malloc( sizeof(*conn) )))
    {
        close( fds[0] );
        return STATUS_NO_MEMORY;
    }
    conn->fd = fds[0];
    conn->pid = pid;
    conn->pending = 0;
    params->handle = (UINT_PTR)conn;
    params->pid = pid;
    return STATUS_SUCCESS;
}

static BOOL read_all( int fd, void *data, size_t size )
{
    char *p = data;
    while (size)
    {
        ssize_t n = read( fd, p, size );
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return FALSE;
        p += n;
        size -= n;
    }
    return TRUE;
}

static NTSTATUS host_send( void *args )
{
    const struct host_send_params *params = args;
    struct connection *conn = (struct connection *)(UINT_PTR)params->handle;
    const char *p = params->data;
    size_t size = params->size;

    while (size)
    {
        ssize_t n = send( conn->fd, p, size, MSG_NOSIGNAL );
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return STATUS_PIPE_BROKEN;
        p += n;
        size -= n;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS host_recv( void *args )
{
    struct host_recv_params *params = args;
    struct connection *conn = (struct connection *)(UINT_PTR)params->handle;
    UINT size;

    if (!params->data)
    {
        if (!read_all( conn->fd, &size, sizeof(size) )) return STATUS_PIPE_BROKEN;
        conn->pending = params->size = size;
        return STATUS_SUCCESS;
    }
    if (params->size > conn->pending) return STATUS_INVALID_PARAMETER;
    size = conn->pending - params->size;
    conn->pending = 0;
    if (!read_all( conn->fd, params->data, params->size )) return STATUS_PIPE_BROKEN;
    while (size)
    {
        char rest[4096];
        UINT len = min( size, sizeof(rest) );
        if (!read_all( conn->fd, rest, len )) return STATUS_PIPE_BROKEN;
        size -= len;
    }
    return STATUS_SUCCESS;
}

/* the host leaves when its socket closes, and a reader waiting on it wakes up */
static NTSTATUS host_shutdown( void *args )
{
    const struct host_close_params *params = args;
    struct connection *conn = (struct connection *)(UINT_PTR)params->handle;

    shutdown( conn->fd, SHUT_RDWR );
    return STATUS_SUCCESS;
}

/* whether the host has gone within ms milliseconds (and is reaped) */
static BOOL host_gone_within( pid_t pid, int ms )
{
    for (; ms > 0; ms -= 100)
    {
        pid_t ret = waitpid( pid, NULL, WNOHANG );
        if (ret == pid || (ret < 0 && errno != EINTR)) return TRUE;
        usleep( 100000 );
    }
    return FALSE;
}

/* waits for a host that is leaving, so that it does not stay behind as a zombie; one that
 * does not leave (a hung shutdown) is ended: it would keep the profile locked */
static void *reap_host( void *arg )
{
    pid_t pid = (pid_t)(UINT_PTR)arg;
    if (host_gone_within( pid, 20000 )) return NULL;
    ERR( "wv2host %d did not exit; ending it\n", (int)pid );
    kill( pid, SIGTERM );
    if (host_gone_within( pid, 5000 )) return NULL;
    kill( pid, SIGKILL );
    while (waitpid( pid, NULL, 0 ) < 0 && errno == EINTR) ;
    return NULL;
}

/* ends a host that does not answer (it never became ready): its socket then closes */
static NTSTATUS host_kill( void *args )
{
    const struct host_close_params *params = args;
    struct connection *conn = (struct connection *)(UINT_PTR)params->handle;

    if (conn->pid > 0) kill( conn->pid, SIGKILL );
    return STATUS_SUCCESS;
}

static NTSTATUS host_close( void *args )
{
    const struct host_close_params *params = args;
    struct connection *conn = (struct connection *)(UINT_PTR)params->handle;
    pthread_t thread;

    close( conn->fd );
    /* the host leaves once its socket is closed */
    if (conn->pid > 0 && waitpid( conn->pid, NULL, WNOHANG ) == 0 &&
        !pthread_create( &thread, NULL, reap_host, (void *)(UINT_PTR)conn->pid ))
        pthread_detach( thread );
    free( conn );
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    host_start,
    host_send,
    host_recv,
    host_shutdown,
    host_close,
    host_version,
    host_kill,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );

#ifdef _WIN64

/* 32-bit applications under WoW64: the same calls with 32-bit pointers */

typedef ULONG PTR32;

static NTSTATUS wow64_host_start( void *args )
{
    struct
    {
        PTR32 cache_path;
        PTR32 drive_c;
        PTR32 host_args;
        UINT64 handle;
        UINT pid;
    } *params32 = args;
    struct host_start_params params =
    {
        ULongToPtr( params32->cache_path ),
        ULongToPtr( params32->drive_c ),
        ULongToPtr( params32->host_args ),
    };
    NTSTATUS status = host_start( &params );

    params32->handle = params.handle;
    params32->pid = params.pid;
    return status;
}

static NTSTATUS wow64_host_send( void *args )
{
    struct
    {
        UINT64 handle;
        PTR32 data;
        UINT size;
    } *params32 = args;
    struct host_send_params params = { params32->handle, ULongToPtr( params32->data ), params32->size };

    return host_send( &params );
}

static NTSTATUS wow64_host_recv( void *args )
{
    struct
    {
        UINT64 handle;
        PTR32 data;
        UINT size;
    } *params32 = args;
    struct host_recv_params params = { params32->handle, ULongToPtr( params32->data ), params32->size };
    NTSTATUS status = host_recv( &params );

    params32->size = params.size;
    return status;
}

static NTSTATUS wow64_host_version( void *args )
{
    struct
    {
        PTR32 version;
        UINT size;
    } *params32 = args;
    struct host_version_params params = { ULongToPtr( params32->version ), params32->size };

    return host_version( &params );
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    wow64_host_start,
    wow64_host_send,
    wow64_host_recv,
    host_shutdown,  /* only a 64-bit handle */
    host_close,
    wow64_host_version,
    host_kill,      /* only a 64-bit handle */
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count );

#endif /* _WIN64 */
