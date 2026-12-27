/*
 * Messages to and from wv2host, and event handler lists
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

#include "private.h"
#include "unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

/* Encoding */

static void msg_reserve( struct msg_writer *w, UINT size )
{
    UINT capacity;
    char *buf;

    if (w->failed || w->size + size <= w->capacity) return;
    capacity = max( w->capacity * 2, w->size + size + 256 );
    if (!(buf = realloc( w->buf, capacity )))
    {
        w->failed = TRUE;
        return;
    }
    w->buf = buf;
    w->capacity = capacity;
}

static void msg_put32( struct msg_writer *w, UINT value )
{
    msg_reserve( w, 4 );
    if (w->failed) return;
    memcpy( w->buf + w->size, &value, 4 );
    w->size += 4;
}

void msg_start( struct msg_writer *w, UINT type, UINT view, UINT req )
{
    memset( w, 0, sizeof(*w) );
    msg_put32( w, 0 );  /* size, set when sent */
    msg_put32( w, type );
    msg_put32( w, view );
    msg_put32( w, req );
}

void msg_add( struct msg_writer *w, const void *data, UINT size )
{
    msg_put32( w, size );
    msg_reserve( w, size );
    if (w->failed) return;
    memcpy( w->buf + w->size, data, size );
    w->size += size;
}

void msg_add_str( struct msg_writer *w, const char *str )
{
    msg_add( w, str, str ? strlen( str ) : 0 );
}

void msg_add_wstr( struct msg_writer *w, const WCHAR *str )
{
    char *utf8 = wstr_to_utf8( str ? str : L"" );
    msg_add_str( w, utf8 );
    free( utf8 );
}

void msg_add_int( struct msg_writer *w, INT64 value )
{
    char buf[32];
    sprintf( buf, "%I64d", value );
    msg_add_str( w, buf );
}

char *msg_str( const struct msg *msg, UINT field )
{
    char *ret;
    UINT len = field < msg->count ? msg->lengths[field] : 0;

    if (!(ret = malloc( len + 1 ))) return NULL;
    if (len) memcpy( ret, msg->fields[field], len );
    ret[len] = 0;
    return ret;
}

WCHAR *msg_wstr( const struct msg *msg, UINT field )
{
    if (field >= msg->count) return utf8_to_wstr( "", 0 );
    return utf8_to_wstr( msg->fields[field], msg->lengths[field] );
}

INT64 msg_int( const struct msg *msg, UINT field )
{
    char buf[32];
    UINT len = field < msg->count ? min( msg->lengths[field], sizeof(buf) - 1 ) : 0;

    memcpy( buf, field < msg->count ? msg->fields[field] : "", len );
    buf[len] = 0;
    return _atoi64( buf );
}

/* Connection */

struct view_target
{
    struct list entry;
    UINT view;
    HWND window;
};

/* One browser process per user data folder, shared by the environments using it as
 * WebView2 does: Chromium locks the folder for a single process. */
struct host
{
    struct list entry;      /* in hosts */
    LONG ref;
    UINT64 handle;
    DWORD pid;
    HANDLE thread;
    char *cache_path;
    CRITICAL_SECTION cs;    /* views, ready, sending */
    struct list views;      /* view 0: the environments */
    LONG next_req, next_view;
    WCHAR browser_version[64];
    WCHAR profile_folder[32];   /* of its profiles, in the user data folder */
    BOOL ready;
    BOOL closed;
};

static struct list hosts = LIST_INIT( hosts );
static CRITICAL_SECTION hosts_cs;
static CRITICAL_SECTION_DEBUG hosts_cs_debug =
{
    0, 0, &hosts_cs,
    { &hosts_cs_debug.ProcessLocksList, &hosts_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": hosts_cs") }
};
static CRITICAL_SECTION hosts_cs = { &hosts_cs_debug, -1, 0, 0, 0, 0 };

static void post_simple( HWND window, UINT type, UINT view )
{
    struct msg *msg;

    if (!(msg = calloc( 1, sizeof(*msg) ))) return;
    msg->type = type;
    msg->view = view;
    if (!PostMessageW( window, WM_WV2_MESSAGE, 0, (LPARAM)msg )) free( msg );
}

static HWND find_view_window( struct host *host, UINT view )
{
    struct view_target *target;
    HWND ret = NULL;

    EnterCriticalSection( &host->cs );
    LIST_FOR_EACH_ENTRY( target, &host->views, struct view_target, entry )
        if (target->view == view && !ret) ret = target->window;
    LeaveCriticalSection( &host->cs );
    return ret;
}

/* The host waits for an answer to every request below: when nobody can answer one (its
 * WebView is closed or gone, or its message window was destroyed with the message queued),
 * answer it ourselves, safely: deny, cancel or leave it to the browser. A request missing
 * here would leave the browser waiting (see request_sync in wv2host.cc). */
void host_reply_default( struct host *host, const struct msg *msg )
{
    struct msg_writer w;
    int value;

    switch (msg->type)
    {
    /* the first field 0: go on as the browser would (no handler, ...) */
    case WV2_NEW_WINDOW:
    case WV2_ACCELERATOR_KEY:
    case WV2_RESOURCE_REQUEST:
    case WV2_SCRIPT_DIALOG:          /* dismissed */
    case WV2_PERMISSION_REQUEST:     /* denied */
        value = 0;
        break;
    /* the first field 1: cancel */
    case WV2_NAVIGATION_STARTING:    /* undecided: it asks no server */
    case WV2_FRAME_NAVIGATION_STARTING:
    case WV2_DOWNLOAD_STARTING:
    case WV2_BASIC_AUTH_REQUEST:
    case WV2_SERVER_CERT_ERROR:      /* 1 is CANCEL: 0 would be ALWAYS_ALLOW */
    case WV2_CLIENT_CERT_REQUEST:
    case WV2_SCREEN_CAPTURE_STARTING:
        value = 1;
        break;
    case WV2_CONTEXT_MENU_REQUEST:   /* handled, nothing selected: no menu */
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, 1 );
        msg_add_int( &w, -1 );
        host_send( host, &w );
        return;
    case WV2_HOST_OBJECT_CALL:
        msg_start( &w, WV2_HOST_OBJECT_RESULT, msg->view, msg->req );
        msg_add_int( &w, 0 );
        msg_add_str( &w, "the WebView is gone" );
        host_send( host, &w );
        return;
    default:
        return;
    }
    msg_start( &w, WV2_REPLY, msg->view, msg->req );
    msg_add_int( &w, value );
    host_send( host, &w );
}

static struct msg *parse_msg( char *data, UINT size )
{
    struct msg *msg;
    UINT pos = 12, len;

    if (size < 12 || !(msg = malloc( offsetof(struct msg, data[size]) ))) return NULL;
    memcpy( msg->data, data, size );
    memcpy( &msg->type, msg->data, 4 );
    memcpy( &msg->view, msg->data + 4, 4 );
    memcpy( &msg->req, msg->data + 8, 4 );
    msg->count = 0;
    while (pos + 4 <= size && msg->count < ARRAY_SIZE(msg->fields))
    {
        memcpy( &len, msg->data + pos, 4 );
        pos += 4;
        if (len > size - pos) break;
        msg->fields[msg->count] = msg->data + pos;
        msg->lengths[msg->count++] = len;
        pos += len;
    }
    return msg;
}

static DWORD CALLBACK reader_thread( void *arg )
{
    struct host *host = arg;
    struct host_recv_params params;
    struct view_target *target;
    struct msg *msg;
    char *data, header[12];
    BOOL cut;
    HWND window;

    SetThreadDescription( GetCurrentThread(), L"wine_webview2_host" );
    for (;;)
    {
        params.handle = host->handle;
        params.data = NULL;
        if (WINE_UNIX_CALL( unix_host_recv, &params )) break;
        cut = FALSE;
        if (!(data = malloc( params.size )))
        {
            /* a large body in a 32-bit application, say: go on with what kind of message it was */
            ERR( "no memory for a message of %u bytes\n", params.size );
            if (params.size < sizeof(header)) break;
            params.size = sizeof(header);
            cut = TRUE;
        }
        params.data = data ? data : header;
        if (WINE_UNIX_CALL( unix_host_recv, &params ))
        {
            free( data );
            break;
        }
        if (!(msg = parse_msg( params.data, params.size )) && params.size > sizeof(header))
        {
            cut = TRUE;
            msg = parse_msg( params.data, sizeof(header) );
        }
        free( data );
        if (!msg) continue;
        if (cut && msg->type != WV2_RESPONSE_CONTENT_RESULT)    /* without its fields that one is a failure */
        {
            host_reply_default( host, msg );
            free( msg );
            continue;
        }
        TRACE( "message %u view %u req %u, %u fields\n", msg->type, msg->view, msg->req, msg->count );

        if (msg->type == WV2_READY && msg_int( msg, 0 ) != WV2_PROTOCOL_VERSION)
        {
            /* a wv2host from another build: its messages would be misread */
            ERR( "wv2host speaks protocol %I64d, this loader %d: install the loader and wv2host of the same build\n",
                 msg_int( msg, 0 ), WV2_PROTOCOL_VERSION );
            free( msg );
            break;
        }
        if (msg->type == WV2_READY && msg->count > 1)
        {
            char *version = msg_str( msg, 1 ), *chromium = strstr( version, "chromium-" );
            MultiByteToWideChar( CP_UTF8, 0, chromium ? chromium + 9 : version, -1, host->browser_version,
                                 ARRAY_SIZE(host->browser_version) - 1 );
            free( version );
            if (msg->count > 2)
            {
                char *folder = msg_str( msg, 2 );
                MultiByteToWideChar( CP_UTF8, 0, folder, -1, host->profile_folder, ARRAY_SIZE(host->profile_folder) - 1 );
                free( folder );
            }
            EnterCriticalSection( &host->cs );
            host->ready = TRUE;
            LIST_FOR_EACH_ENTRY( target, &host->views, struct view_target, entry )
                if (!target->view) post_simple( target->window, WV2_READY, 0 );
            LeaveCriticalSection( &host->cs );
            free( msg );
            continue;
        }
        if (!(window = find_view_window( host, msg->view )) || !PostMessageW( window, WM_WV2_MESSAGE, 0, (LPARAM)msg ))
        {
            host_reply_default( host, msg );
            free( msg );
        }
    }

    TRACE( "host %p closed\n", host );
    host->closed = TRUE;
    /* tell everyone the browser process is gone */
    EnterCriticalSection( &host->cs );
    LIST_FOR_EACH_ENTRY( target, &host->views, struct view_target, entry )
        post_simple( target->window, WV2_PROCESS_FAILED, target->view );
    LeaveCriticalSection( &host->cs );
    return 0;
}

static void host_destroy( struct host *host )
{
    struct host_close_params params;
    struct view_target *target, *next;

    params.handle = host->handle;
    WINE_UNIX_CALL( unix_host_shutdown, &params );
    if (host->thread)
    {
        WaitForSingleObject( host->thread, INFINITE );
        CloseHandle( host->thread );
    }
    WINE_UNIX_CALL( unix_host_close, &params );
    LIST_FOR_EACH_ENTRY_SAFE( target, next, &host->views, struct view_target, entry ) free( target );
    host->cs.DebugInfo->Spare[0] = 0;
    DeleteCriticalSection( &host->cs );
    free( host->cache_path );
    free( host );
}

static struct host *host_spawn( const char *cache_path, const char *drive_c, const char *host_args )
{
    struct host_start_params params = {0};
    struct host *host;
    NTSTATUS status;

    params.cache_path = cache_path;
    params.drive_c = drive_c;
    params.host_args = host_args;
    if ((status = WINE_UNIX_CALL( unix_host_start, &params )))
    {
        ERR( "failed to start the browser engine, status %#lx\n", status );
        return NULL;
    }
    if (!(host = calloc( 1, sizeof(*host) )))
    {
        struct host_close_params close = {params.handle};
        WINE_UNIX_CALL( unix_host_close, &close );
        return NULL;
    }
    host->ref = 1;
    host->handle = params.handle;
    host->pid = params.pid;
    /* what the environment answers until the host reports its own: the installed engine's */
    {
        struct host_version_params version;
        char buf[64];

        version.version = buf;
        version.size = sizeof(buf);
        if (WINE_UNIX_CALL( unix_host_version, &version )) strcpy( buf, "156.0.0.0" );
        MultiByteToWideChar( CP_UTF8, 0, buf, -1, host->browser_version, ARRAY_SIZE(host->browser_version) - 1 );
    }
    wcscpy( host->profile_folder, L"EBWebView" );
    list_init( &host->views );
    InitializeCriticalSectionEx( &host->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO );
    host->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": host.cs");
    if (!(host->cache_path = strdup( cache_path )) ||
        !(host->thread = CreateThread( NULL, 0, reader_thread, host, 0, NULL )))
    {
        host_destroy( host );
        return NULL;
    }
    return host;
}

/* The host of the user data folder, started if needed; the environment window gets
 * WV2_READY once it is. */
HRESULT host_start( const WCHAR *user_data_folder, const char *host_args, HWND window, struct host **out )
{
    struct host *host;
    char *unix_path, *drive_c = NULL;
    BOOL found = FALSE;
    static const WCHAR root[] = {'C', ':', '\\', 0};

    if (!(unix_path = wine_get_unix_file_name( user_data_folder ))) return HRESULT_FROM_WIN32( ERROR_PATH_NOT_FOUND );
    drive_c = wine_get_unix_file_name( root );
    EnterCriticalSection( &hosts_cs );
    LIST_FOR_EACH_ENTRY( host, &hosts, struct host, entry )
    {
        if (host->closed || strcmp( host->cache_path, unix_path )) continue;
        host_add_ref( host );
        found = TRUE;
        break;
    }
    if (!found && (host = host_spawn( unix_path, drive_c ? drive_c : "", host_args ))) list_add_tail( &hosts, &host->entry );
    LeaveCriticalSection( &hosts_cs );
    HeapFree( GetProcessHeap(), 0, unix_path );
    if (drive_c) HeapFree( GetProcessHeap(), 0, drive_c );
    if (!host) return HRESULT_FROM_WIN32( ERROR_FILE_NOT_FOUND );

    host_register_view( host, 0, window );
    EnterCriticalSection( &host->cs );
    if (host->ready) post_simple( window, WV2_READY, 0 );
    LeaveCriticalSection( &host->cs );
    TRACE( "%s host %p for %s\n", found ? "sharing" : "started", host, debugstr_w( user_data_folder ) );
    *out = host;
    return S_OK;
}

/* a message as if from the host for an object's message window */
void post_loader_message( HWND window, UINT type, UINT view )
{
    post_simple( window, type, view );
}

void host_add_ref( struct host *host )
{
    InterlockedIncrement( &host->ref );
}

/* Ends a host that does not answer: its reader then sees it go, as for a crash */
void host_kill( struct host *host )
{
    struct host_close_params params;

    params.handle = host->handle;
    WINE_UNIX_CALL( unix_host_kill, &params );
}

void host_release( struct host *host )
{
    EnterCriticalSection( &hosts_cs );
    if (InterlockedDecrement( &host->ref ) > 0)
    {
        LeaveCriticalSection( &hosts_cs );
        return;
    }
    list_remove( &host->entry );
    LeaveCriticalSection( &hosts_cs );
    host_destroy( host );
}

/* An environment leaving its host */
void host_detach( struct host *host, HWND window )
{
    struct view_target *target, *next;

    EnterCriticalSection( &host->cs );
    LIST_FOR_EACH_ENTRY_SAFE( target, next, &host->views, struct view_target, entry )
    {
        if (target->view || target->window != window) continue;
        list_remove( &target->entry );
        free( target );
    }
    LeaveCriticalSection( &host->cs );
    host_release( host );
}

HRESULT host_send( struct host *host, struct msg_writer *w )
{
    struct host_send_params params;
    NTSTATUS status;

    if (w->failed)
    {
        free( w->buf );
        return E_OUTOFMEMORY;
    }
    *(UINT *)w->buf = w->size - 4;
    params.handle = host->handle;
    params.data = w->buf;
    params.size = w->size;
    EnterCriticalSection( &host->cs );
    status = host->closed ? STATUS_PIPE_BROKEN : WINE_UNIX_CALL( unix_host_send, &params );
    LeaveCriticalSection( &host->cs );
    free( w->buf );
    w->buf = NULL;
    return status ? HRESULT_FROM_NT( status ) : S_OK;
}

UINT host_new_request( struct host *host )
{
    return InterlockedIncrement( &host->next_req );
}

UINT host_new_view( struct host *host )
{
    return InterlockedIncrement( &host->next_view );
}

DWORD host_pid( struct host *host )
{
    return host->pid;
}

const WCHAR *host_browser_version( struct host *host )
{
    return host->browser_version;
}

/* EBWebView, or the folder of a second application on the same user data folder */
const WCHAR *host_profile_folder( struct host *host )
{
    return host->profile_folder;
}

void host_register_view( struct host *host, UINT view, HWND window )
{
    struct view_target *target;

    if (!(target = malloc( sizeof(*target) ))) return;
    target->view = view;
    target->window = window;
    EnterCriticalSection( &host->cs );
    list_add_tail( &host->views, &target->entry );
    LeaveCriticalSection( &host->cs );
}

void host_unregister_view( struct host *host, UINT view )
{
    struct view_target *target, *next;

    EnterCriticalSection( &host->cs );
    LIST_FOR_EACH_ENTRY_SAFE( target, next, &host->views, struct view_target, entry )
    {
        if (target->view != view) continue;
        list_remove( &target->entry );
        free( target );
    }
    LeaveCriticalSection( &host->cs );
}

/* Events */

struct handler_entry
{
    struct list entry;
    EventRegistrationToken token;
    IUnknown *handler;
};

static LONG64 next_token;

void event_list_init( struct event_list *list )
{
    list_init( &list->handlers );
}

void event_list_clear( struct event_list *list )
{
    struct handler_entry *entry, *next;

    LIST_FOR_EACH_ENTRY_SAFE( entry, next, &list->handlers, struct handler_entry, entry )
    {
        list_remove( &entry->entry );
        IUnknown_Release( entry->handler );
        free( entry );
    }
}

HRESULT event_add( struct event_list *list, IUnknown *handler, EventRegistrationToken *token )
{
    struct handler_entry *entry;

    if (!handler || !token) return E_POINTER;
    if (!(entry = malloc( sizeof(*entry) ))) return E_OUTOFMEMORY;
    entry->token.value = InterlockedIncrement64( &next_token );
    entry->handler = handler;
    IUnknown_AddRef( handler );
    list_add_tail( &list->handlers, &entry->entry );
    *token = entry->token;
    return S_OK;
}

HRESULT event_remove( struct event_list *list, EventRegistrationToken token )
{
    struct handler_entry *entry;

    LIST_FOR_EACH_ENTRY( entry, &list->handlers, struct handler_entry, entry )
    {
        if (entry->token.value != token.value) continue;
        list_remove( &entry->entry );
        IUnknown_Release( entry->handler );
        free( entry );
        break;
    }
    return S_OK;
}

BOOL event_has_handlers( const struct event_list *list )
{
    return !list_empty( &list->handlers );
}

/* All WebView2 event handlers are IUnknown with Invoke( sender, args ) next. */
typedef struct
{
    IUnknownVtbl unknown;
    HRESULT (STDMETHODCALLTYPE *Invoke)( IUnknown *This, IUnknown *sender, IUnknown *args );
} event_handler_vtbl;

void event_invoke( struct event_list *list, IUnknown *sender, IUnknown *args )
{
    struct handler_entry *entry;
    IUnknown **handlers;
    IErrorInfo *record;
    UINT count = 0, i;

    /* handlers may add or remove handlers */
    count = list_count( &list->handlers );
    if (!count || !(handlers = malloc( count * sizeof(*handlers) ))) return;
    message_delivered();
    i = 0;
    LIST_FOR_EACH_ENTRY( entry, &list->handlers, struct handler_entry, entry )
    {
        handlers[i] = entry->handler;
        IUnknown_AddRef( handlers[i] );
        i++;
    }
    record = error_record_take();   /* not every event comes with a message of the browser */
    for (i = 0; i < count; i++)
    {
        const event_handler_vtbl *vtbl = (const event_handler_vtbl *)handlers[i]->lpVtbl;
        HRESULT hr = vtbl->Invoke( handlers[i], sender, args );
        if (FAILED(hr)) WARN( "handler %p failed, hr %#lx\n", handlers[i], hr );
        IUnknown_Release( handlers[i] );
    }
    message_returned();
    error_record_put_back( record );
    free( handlers );
}
