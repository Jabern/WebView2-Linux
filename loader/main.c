/*
 * WebView2Loader: the WebView2 environment, on a native Chromium (CEF)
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
#include "shlobj.h"
#include "shellapi.h"
#include "unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

/* Message windows: WM_WV2_MESSAGE carries a struct msg for an object of ours.
 *
 * The object may be released on another thread while its window's thread handles a message.
 * The window's thread takes a reference on it, and the releasing thread detaches it, under
 * one lock: a reference is taken only from a count that is not zero yet, and once detached,
 * nothing reaches the object. */

struct message_target
{
    void (*callback)( void *context, struct msg *msg );   /* NULL once its object is gone */
    void *context;
    LONG *ref;           /* the object's reference count */
    struct host *host;   /* answers what the browser waits for while its object goes */
};

static CRITICAL_SECTION message_cs;
static CRITICAL_SECTION_DEBUG message_cs_debug =
{
    0, 0, &message_cs,
    { &message_cs_debug.ProcessLocksList, &message_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": message_cs") }
};
static CRITICAL_SECTION message_cs = { &message_cs_debug, -1, 0, 0, 0, 0 };

void message_lock( void )   { EnterCriticalSection( &message_cs ); }
void message_unlock( void ) { LeaveCriticalSection( &message_cs ); }

/* a reference from a count that is not zero: an object whose count is zero is going */
BOOL object_try_ref( LONG *ref )
{
    LONG count;

    while ((count = ReadNoFence( ref )))
        if (InterlockedCompareExchange( ref, count + 1, count ) == count) return TRUE;
    return FALSE;
}

#define WM_WV2_DESTROY (WM_APP + 0x7a3)

/* the object of a message window with a reference for the caller, or NULL once it is going */
void *message_window_object( HWND hwnd )
{
    struct message_target *target;
    void *context = NULL;

    message_lock();
    if ((target = (struct message_target *)GetWindowLongPtrW( hwnd, GWLP_USERDATA )) &&
        target->callback && object_try_ref( target->ref ))
        context = target->context;
    message_unlock();
    return context;
}

/* answer what the browser waits for in a message for an object that is going */
static void message_reply_default( struct message_target *target, struct msg *m )
{
    message_lock();
    if (target && target->host && m && m->req) host_reply_default( target->host, m );
    message_unlock();
}

/* While an application's NavigationStarting handler runs, nothing else of ours is called on its
 * thread, as in Edge: messages a nested message loop takes from the queue are held, in order,
 * until the handler has returned. */

#define WM_WV2_HELD (WM_APP + 0x7a4)

struct held_message
{
    struct list entry;
    HWND hwnd;
    struct msg *msg;
};

struct held_thread
{
    struct list entry;
    DWORD tid;
    UINT depth;            /* handlers running */
    struct list messages;
};

static struct list held_threads = LIST_INIT( held_threads );   /* under message_cs */

static struct held_thread *held_thread_find( void )
{
    struct held_thread *thread;

    LIST_FOR_EACH_ENTRY( thread, &held_threads, struct held_thread, entry )
        if (thread->tid == GetCurrentThreadId()) return thread;
    return NULL;
}

void messages_hold( void )
{
    struct held_thread *thread;

    message_lock();
    if (!(thread = held_thread_find()) && (thread = calloc( 1, sizeof(*thread) )))
    {
        thread->tid = GetCurrentThreadId();
        list_init( &thread->messages );
        list_add_tail( &held_threads, &thread->entry );
    }
    if (thread) thread->depth++;
    message_unlock();
}

/* the held messages are handled once the current one is done */
void messages_unhold( void )
{
    struct held_thread *thread;

    message_lock();
    if ((thread = held_thread_find()) && thread->depth) thread->depth--;
    message_unlock();
}

static BOOL message_held( HWND hwnd, struct msg *m )
{
    struct held_thread *thread;
    struct held_message *held = NULL;

    message_lock();
    if ((thread = held_thread_find()) && thread->depth && (held = malloc( sizeof(*held) )))
    {
        held->hwnd = hwnd;
        held->msg = m;
        list_add_tail( &thread->messages, &held->entry );
    }
    message_unlock();
    return !!held;
}

/* the next held message of the thread once no handler runs, or of one window that is going */
static struct msg *message_take_held( HWND *hwnd, BOOL going )
{
    struct held_thread *thread;
    struct held_message *held;
    struct msg *m = NULL;

    message_lock();
    if ((thread = held_thread_find()) && (going || !thread->depth))
    {
        LIST_FOR_EACH_ENTRY( held, &thread->messages, struct held_message, entry )
        {
            if (going && held->hwnd != *hwnd) continue;
            *hwnd = held->hwnd;
            m = held->msg;
            list_remove( &held->entry );
            free( held );
            break;
        }
        if (!thread->depth && list_empty( &thread->messages ))
        {
            list_remove( &thread->entry );
            free( thread );
        }
        else if (m && !going)
        {
            /* a handler that waits in a message loop of its own gets the rest there */
            held = LIST_ENTRY( list_head( &thread->messages ), struct held_message, entry );
            PostMessageW( held->hwnd, WM_WV2_HELD, 0, 0 );
        }
    }
    message_unlock();
    return m;
}

/* answer and drop the messages still queued for a window whose object is gone */
static void message_window_drain( HWND hwnd, struct message_target *target )
{
    MSG queued;
    struct msg *held;

    while ((held = message_take_held( &hwnd, TRUE )))
    {
        message_reply_default( target, held );
        free( held );
    }
    while (PeekMessageW( &queued, hwnd, WM_WV2_MESSAGE, WM_WV2_MESSAGE, PM_REMOVE ))
    {
        struct msg *m = (struct msg *)queued.lParam;
        message_reply_default( target, m );
        free( m );
    }
}

/* A call into the application that fails can leave an error record (IErrorInfo) on the thread, and .NET's
 * always do. It is for the caller, which is this loader. Left there, the next call of the application that
 * fails, of any system function, takes it for its own: .NET then throws that exception instead of one the
 * application is prepared for. So the thread gets back what it had before the call. */
IErrorInfo *error_record_take( void )
{
    IErrorInfo *info = NULL;

    if (GetErrorInfo( 0, &info ) != S_OK) return NULL;
    return info;
}

void error_record_put_back( IErrorInfo *info )
{
    IErrorInfo *left = error_record_take();

    /* first, and off the thread: releasing it may call into the application */
    if (left) IErrorInfo_Release( left );
    SetErrorInfo( 0, info );
    if (info) IErrorInfo_Release( info );
}

/* While one of its handlers runs a message loop, a dialog's for example, an application still gets
 * events and results here. Edge keeps them until the handler has returned, and some application may
 * count on that: say once for each kind that it happens. */

struct delivery
{
    struct list entry;
    DWORD tid;
    UINT type, view;
    UINT called;       /* handlers of the application that run */
};

static struct list deliveries = LIST_INIT( deliveries );   /* the innermost first, under message_cs */

static const char *message_name( UINT type )
{
    static const struct { UINT type; const char *name; } names[] =
    {
        { WV2_CREATED, "controller created" },
        { WV2_NAVIGATION_STARTING, "NavigationStarting" }, { WV2_SOURCE_CHANGED, "SourceChanged" },
        { WV2_CONTENT_LOADING, "ContentLoading" }, { WV2_DOM_CONTENT_LOADED, "DOMContentLoaded" },
        { WV2_NAVIGATION_COMPLETED, "NavigationCompleted" }, { WV2_HISTORY_CHANGED, "HistoryChanged" },
        { WV2_TITLE_CHANGED, "DocumentTitleChanged" }, { WV2_SCRIPT_RESULT, "ExecuteScript completed" },
        { WV2_HOST_OBJECT_CALL, "host object call" }, { WV2_RESOURCE_REQUEST, "WebResourceRequested" },
        { WV2_NEW_WINDOW, "NewWindowRequested" }, { WV2_ACCELERATOR_KEY, "AcceleratorKeyPressed" },
        { WV2_WEB_MESSAGE, "WebMessageReceived" },
        { WV2_PROCESS_FAILED, "ProcessFailed" }, { WV2_CDP_RESULT, "CallDevToolsProtocolMethod completed" },
        { WV2_CDP_EVENT, "DevToolsProtocolEventReceived" }, { WV2_CAPTURE_RESULT, "CapturePreview completed" },
        { WV2_PRINT_RESULT, "print completed" }, { WV2_FAVICON_URI, "FaviconChanged" },
        { WV2_FAVICON_RESULT, "GetFavicon completed" },
        { WV2_SCRIPT_DIALOG, "ScriptDialogOpening" }, { WV2_PERMISSION_REQUEST, "PermissionRequested" },
        { WV2_DOWNLOAD_STARTING, "DownloadStarting" }, { WV2_DOWNLOAD_UPDATED, "download changed" },
        { WV2_CONTEXT_MENU_REQUEST, "ContextMenuRequested" }, { WV2_COOKIES_RESULT, "GetCookies completed" },
        { WV2_FRAME_CREATED, "FrameCreated" }, { WV2_FRAME_DESTROYED, "frame Destroyed" },
        { WV2_FRAME_NAVIGATION_STARTING, "FrameNavigationStarting" },
        { WV2_FRAME_NAVIGATION_COMPLETED, "FrameNavigationCompleted" },
        { WV2_RESOURCE_RESPONSE, "WebResourceResponseReceived" },
        { WV2_RESPONSE_CONTENT_RESULT, "GetContent completed" },
        { WV2_CLEAR_DATA_DONE, "ClearBrowsingData completed" }, { WV2_ZOOM_CHANGED, "ZoomFactorChanged" },
        { WV2_WINDOW_CLOSE, "WindowCloseRequested" },
    };
    UINT i;

    for (i = 0; i < ARRAY_SIZE(names); i++) if (names[i].type == type) return names[i].name;
    return NULL;
}

/* A handler of the application is about to be called for the message this thread handles */
void message_delivered( void )
{
    static struct { UINT outer, type, view; } said[64];
    static UINT count;
    struct delivery *delivery, *current = NULL, *outer = NULL;
    UINT i, type = 0, around = 0, view = 0;

    message_lock();
    LIST_FOR_EACH_ENTRY( delivery, &deliveries, struct delivery, entry )
    {
        if (delivery->tid != GetCurrentThreadId()) continue;
        if (!current) current = delivery;
        else if (delivery->called) { outer = delivery; break; }
    }
    if (current && !current->called++)
    {
        if (outer)
        {
            for (i = 0; i < count; i++)
                if (said[i].outer == outer->type && said[i].type == current->type && said[i].view == current->view) break;
            if (i == count && count < ARRAY_SIZE(said))
            {
                around = said[i].outer = outer->type;
                type = said[i].type = current->type;
                view = said[i].view = current->view;
                count++;
            }
        }
    }
    message_unlock();
    if (type)
    {
        const char *what = message_name( type ), *handler = message_name( around );
        MESSAGE( "webview2: WebView %u: %s (%u) while the handler of %s (%u) runs a message loop\n", view,
                 what ? what : "event", type, handler ? handler : "event", around );
    }
}

/* The handlers of an event have returned; the loader may go on with the message, or show a dialog */
void message_returned( void )
{
    struct delivery *delivery;

    message_lock();
    LIST_FOR_EACH_ENTRY( delivery, &deliveries, struct delivery, entry )
        if (delivery->tid == GetCurrentThreadId())
        {
            if (delivery->called) delivery->called--;
            break;
        }
    message_unlock();
}

static void message_dispatch( HWND hwnd, struct msg *m )
{
    struct message_target *target = (struct message_target *)GetWindowLongPtrW( hwnd, GWLP_USERDATA );
    void *context = message_window_object( hwnd );
    struct delivery *delivery;
    IErrorInfo *record = error_record_take();

    /* not on the stack: a handler may end the thread */
    if ((delivery = calloc( 1, sizeof(*delivery) )))
    {
        delivery->tid = GetCurrentThreadId();
        delivery->type = m->type;
        delivery->view = m->view;
        message_lock();
        list_add_head( &deliveries, &delivery->entry );
        message_unlock();
    }
    /* the callback releases the reference */
    if (context) target->callback( context, m );
    else message_reply_default( target, m );
    if (delivery)
    {
        message_lock();
        list_remove( &delivery->entry );
        message_unlock();
        free( delivery );
    }
    free( m );
    error_record_put_back( record );
}

static void messages_handle_held( void )
{
    struct msg *m;
    HWND hwnd;

    while ((m = message_take_held( &hwnd, FALSE ))) message_dispatch( hwnd, m );
}

static LRESULT CALLBACK message_wndproc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam )
{
    struct message_target *target = (struct message_target *)GetWindowLongPtrW( hwnd, GWLP_USERDATA );

    if (msg == WM_WV2_MESSAGE)
    {
        struct msg *m = (struct msg *)lparam;

        if (message_held( hwnd, m ))
        {
            /* the browser stands still until it has the answer to these: the key is not handled,
             * there is no menu, an extension is denied its permission */
            if (m->type == WV2_ACCELERATOR_KEY || m->type == WV2_CONTEXT_MENU_REQUEST ||
                (m->type == WV2_PERMISSION_REQUEST && m->count > 4))
            {
                message_reply_default( target, m );
                m->req = 0;
                m->type = 0;
            }
            return 0;
        }
        messages_handle_held();   /* they came first */
        message_dispatch( hwnd, m );
        messages_handle_held();
        return 0;
    }
    if (msg == WM_WV2_HELD)
    {
        messages_handle_held();
        return 0;
    }
    if (msg == WM_WV2_DESTROY)
    {
        message_window_drain( hwnd, target );
        DestroyWindow( hwnd );
        return 0;
    }
    if (msg == WM_NCDESTROY && target) free( target );
    return DefWindowProcW( hwnd, msg, wparam, lparam );
}

/* A message window for an object: callback gets each message with a reference on it taken
 * from ref, which it releases */
HWND message_window_create( void (*callback)( void *, struct msg * ), void *context, LONG *ref )
{
    static const WCHAR class_name[] = L"WineWebView2MessageWindow";
    static BOOL registered;
    struct message_target *target;
    WNDCLASSW wc = {0};
    HWND hwnd;

    if (!registered)
    {
        wc.lpfnWndProc = message_wndproc;
        wc.hInstance = GetModuleHandleW( L"webview2loader.dll" );
        wc.lpszClassName = class_name;
        RegisterClassW( &wc );
        registered = TRUE;
    }
    if (!(target = malloc( sizeof(*target) ))) return NULL;
    target->callback = callback;
    target->context = context;
    target->ref = ref;
    target->host = NULL;
    if (!(hwnd = CreateWindowW( class_name, NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                                GetModuleHandleW( L"webview2loader.dll" ), NULL )))
    {
        free( target );
        return NULL;
    }
    SetWindowLongPtrW( hwnd, GWLP_USERDATA, (LONG_PTR)target );
    return hwnd;
}

/* Detach a message window from its object, which is going: from now on its messages are
 * answered with defaults (the browser waits for an answer to some) and dropped, also those
 * that arrive while the object is torn down. Call it first, on any thread; host must stay
 * until message_window_destroy. */
void message_window_detach( HWND hwnd, struct host *host )
{
    struct message_target *target;

    if (!hwnd || !(target = (struct message_target *)GetWindowLongPtrW( hwnd, GWLP_USERDATA ))) return;
    message_lock();
    if (host) target->host = host;
    target->callback = NULL;
    message_unlock();
}

/* Destroy a detached message window, answering what is queued for it. Only its own thread can
 * destroy it: from another, it is asked to destroy itself. The host may go after this: the
 * object's views are closed by then, and the browser waits for no answer for them. */
void message_window_destroy( HWND hwnd, struct host *host )
{
    struct message_target *target;

    if (!hwnd) return;
    message_window_detach( hwnd, host );
    target = (struct message_target *)GetWindowLongPtrW( hwnd, GWLP_USERDATA );
    if (GetWindowThreadProcessId( hwnd, NULL ) == GetCurrentThreadId())
    {
        message_window_drain( hwnd, target );
        DestroyWindow( hwnd );
        return;
    }
    if (target)
    {
        message_lock();
        target->host = NULL;
        message_unlock();
    }
    PostMessageW( hwnd, WM_WV2_DESTROY, 0, 0 );
}

/* Environment */

struct environment
{
    ICoreWebView2Environment15 ICoreWebView2Environment12_iface;
    LONG ref;
    struct host *host;
    HWND window;
    WCHAR *user_data_folder;
    BOOL starting;    /* the host has not reported in yet: a reference is held for it */
    BOOL awaits_tasks;
    struct event_list new_version_available;
    struct event_list process_infos_changed;
    struct event_list browser_process_exited;
};

static inline struct environment *impl_from_ICoreWebView2Environment12( ICoreWebView2Environment15 *iface )
{
    return CONTAINING_RECORD( iface, struct environment, ICoreWebView2Environment12_iface );
}

/* Whether a page gets the result of a .NET method that returns a Task. The .NET library of older SDKs throws
 * an exception on the application's thread, which may end it, when such a Task fails or has no result. */
BOOL environment_awaits_tasks( ICoreWebView2Environment *iface )
{
    return impl_from_ICoreWebView2Environment12( (ICoreWebView2Environment15 *)iface )->awaits_tasks;
}

ICoreWebView2Environment *environment_iface( struct environment *env )
{
    return (ICoreWebView2Environment *)&env->ICoreWebView2Environment12_iface;
}

static HRESULT STDMETHODCALLTYPE env_QueryInterface( ICoreWebView2Environment15 *iface, REFIID iid, void **out )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );

    if (IsEqualIID( iid, &IID_IUnknown ) || IsEqualIID( iid, &IID_ICoreWebView2Environment ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Environment2 ) || IsEqualIID( iid, &IID_ICoreWebView2Environment3 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Environment4 ) || IsEqualIID( iid, &IID_ICoreWebView2Environment5 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Environment6 ) || IsEqualIID( iid, &IID_ICoreWebView2Environment7 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Environment8 ) || IsEqualIID( iid, &IID_ICoreWebView2Environment9 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Environment10 ) || IsEqualIID( iid, &IID_ICoreWebView2Environment11 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Environment12 ) || IsEqualIID( iid, &IID_ICoreWebView2Environment13 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Environment14 ) || IsEqualIID( iid, &IID_ICoreWebView2Environment15 ))
    {
        *out = &env->ICoreWebView2Environment12_iface;
        IUnknown_AddRef( (IUnknown *)*out );
        return S_OK;
    }
    WARN( "%s not implemented\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE env_AddRef( ICoreWebView2Environment15 *iface )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    ULONG ref = InterlockedIncrement( &env->ref );
    TRACE( "%p increasing refcount to %lu\n", env, ref );
    return ref;
}

static ULONG STDMETHODCALLTYPE env_Release( ICoreWebView2Environment15 *iface )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    ULONG ref = InterlockedDecrement( &env->ref );

    TRACE( "%p decreasing refcount to %lu\n", env, ref );
    if (!ref)
    {
        message_window_detach( env->window, env->host );   /* first: nothing reaches it again */
        event_list_clear( &env->new_version_available );
        event_list_clear( &env->process_infos_changed );
        event_list_clear( &env->browser_process_exited );
        message_window_destroy( env->window, NULL );   /* while the host it answers with stays */
        if (env->host) host_detach( env->host, env->window );   /* and releases it */
        free( env->user_data_folder );
        free( env );
    }
    return ref;
}

static HRESULT STDMETHODCALLTYPE env_CreateCoreWebView2Controller( ICoreWebView2Environment15 *iface, HWND parent,
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *handler )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );

    TRACE( "iface %p, parent %p, handler %p\n", iface, parent, handler );
    if (!handler) return E_POINTER;
    if (!IsWindow( parent )) return E_INVALIDARG;
    return controller_create( env, parent, NULL, handler );
}

static HRESULT STDMETHODCALLTYPE env_CreateWebResourceResponse( ICoreWebView2Environment15 *iface, IStream *content,
        int status, LPCWSTR reason, LPCWSTR headers, ICoreWebView2WebResourceResponse **response )
{
    TRACE( "iface %p, content %p, status %d, reason %s\n", iface, content, status, debugstr_w( reason ) );
    if (!response) return E_POINTER;
    return web_resource_response_create( content, status, reason, headers, response );
}

static HRESULT STDMETHODCALLTYPE env_get_BrowserVersionString( ICoreWebView2Environment15 *iface, LPWSTR *version )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );

    if (!version) return E_POINTER;
    *version = wcsdup_co( host_browser_version( env->host ) );
    return *version ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE env_add_NewBrowserVersionAvailable( ICoreWebView2Environment15 *iface,
        ICoreWebView2NewBrowserVersionAvailableEventHandler *handler, EventRegistrationToken *token )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    return event_add( &env->new_version_available, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE env_remove_NewBrowserVersionAvailable( ICoreWebView2Environment15 *iface,
        EventRegistrationToken token )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    return event_remove( &env->new_version_available, token );
}

static HRESULT STDMETHODCALLTYPE env_get_UserDataFolder( ICoreWebView2Environment15 *iface, LPWSTR *value )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );

    if (!value) return E_POINTER;
    *value = wcsdup_co( env->user_data_folder );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE env_CreateWebResourceRequest( ICoreWebView2Environment15 *iface, LPCWSTR uri,
        LPCWSTR method, IStream *post_data, LPCWSTR headers, ICoreWebView2WebResourceRequest **request )
{
    TRACE( "iface %p, uri %s, method %s\n", iface, debugstr_w( uri ), debugstr_w( method ) );
    if (!uri || !method || !request) return !request ? E_POINTER : E_INVALIDARG;
    return web_resource_request_create( uri, method, post_data, headers, request );
}

static HRESULT STDMETHODCALLTYPE env_CreateCoreWebView2CompositionController( ICoreWebView2Environment15 *iface,
        HWND parent, ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *handler )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );

    TRACE( "iface %p, parent %p, handler %p\n", iface, parent, handler );
    if (!handler) return E_POINTER;
    if (!IsWindow( parent )) return E_INVALIDARG;
    return controller_create_composition( env, parent, NULL, handler );
}

static HRESULT STDMETHODCALLTYPE env_CreateCoreWebView2PointerInfo( ICoreWebView2Environment15 *iface,
        ICoreWebView2PointerInfo **pointer_info )
{
    (void)iface;
    return pointer_info_create( pointer_info );
}

static HRESULT STDMETHODCALLTYPE env_add_BrowserProcessExited( ICoreWebView2Environment15 *iface,
        ICoreWebView2BrowserProcessExitedEventHandler *handler, EventRegistrationToken *token )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    return event_add( &env->browser_process_exited, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE env_remove_BrowserProcessExited( ICoreWebView2Environment15 *iface,
        EventRegistrationToken token )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    return event_remove( &env->browser_process_exited, token );
}

static HRESULT STDMETHODCALLTYPE env_CreatePrintSettings( ICoreWebView2Environment15 *iface,
        ICoreWebView2PrintSettings **print_settings )
{
    (void)iface;
    return print_settings_create( print_settings );
}

static HRESULT STDMETHODCALLTYPE env_add_ProcessInfosChanged( ICoreWebView2Environment15 *iface,
        ICoreWebView2ProcessInfosChangedEventHandler *handler, EventRegistrationToken *token )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    return event_add( &env->process_infos_changed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE env_remove_ProcessInfosChanged( ICoreWebView2Environment15 *iface,
        EventRegistrationToken token )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    return event_remove( &env->process_infos_changed, token );
}

static HRESULT STDMETHODCALLTYPE env_GetProcessInfos( ICoreWebView2Environment15 *iface,
        ICoreWebView2ProcessInfoCollection **value )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    if (!value) return E_POINTER;
    return process_infos_create( host_pid( env->host ), (void **)value );
}

static HRESULT STDMETHODCALLTYPE env_CreateContextMenuItem( ICoreWebView2Environment15 *iface, LPCWSTR label,
        IStream *icon_stream, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND kind, ICoreWebView2ContextMenuItem **item )
{
    (void)iface;
    return context_menu_item_create( label, icon_stream, kind, -1, item );
}

static HRESULT STDMETHODCALLTYPE env_CreateCoreWebView2ControllerOptions( ICoreWebView2Environment15 *iface,
        ICoreWebView2ControllerOptions **options )
{
    (void)iface;
    return controller_options_create( options );
}

static HRESULT STDMETHODCALLTYPE env_CreateCoreWebView2ControllerWithOptions( ICoreWebView2Environment15 *iface,
        HWND parent, ICoreWebView2ControllerOptions *options,
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *handler )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );

    TRACE( "iface %p, parent %p, options %p, handler %p\n", iface, parent, options, handler );
    if (!handler) return E_POINTER;
    if (!IsWindow( parent )) return E_INVALIDARG;
    return controller_create( env, parent, options, handler );
}

static HRESULT STDMETHODCALLTYPE env_CreateCoreWebView2CompositionControllerWithOptions(
        ICoreWebView2Environment15 *iface, HWND parent, ICoreWebView2ControllerOptions *options,
        ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *handler )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );

    TRACE( "iface %p, parent %p, options %p, handler %p\n", iface, parent, options, handler );
    if (!handler) return E_POINTER;
    if (!IsWindow( parent )) return E_INVALIDARG;
    return controller_create_composition( env, parent, options, handler );
}

static HRESULT STDMETHODCALLTYPE env_get_FailureReportFolderPath( ICoreWebView2Environment15 *iface, LPWSTR *value )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    size_t len;
    WCHAR *path;

    if (!value) return E_POINTER;
    len = wcslen( env->user_data_folder ) + wcslen( L"\\Crashpad" ) + 1;
    if (!(path = CoTaskMemAlloc( len * sizeof(WCHAR) ))) return E_OUTOFMEMORY;
    swprintf( path, len, L"%ls\\Crashpad", env->user_data_folder );
    SHCreateDirectoryExW( NULL, path, NULL );
    *value = path;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE env_CreateSharedBuffer( ICoreWebView2Environment15 *iface, UINT64 size,
        ICoreWebView2SharedBuffer **shared_buffer )
{
    (void)iface;
    return shared_buffer_create( size, shared_buffer );
}

static HRESULT STDMETHODCALLTYPE env_GetProcessExtendedInfos( ICoreWebView2Environment15 *iface,
        ICoreWebView2GetProcessExtendedInfosCompletedHandler *handler )
{
    struct environment *env = impl_from_ICoreWebView2Environment12( iface );
    ICoreWebView2ProcessExtendedInfoCollection *collection = NULL;
    HRESULT hr;

    if (!handler) return E_POINTER;
    hr = process_extended_infos_create( host_pid( env->host ), (void **)&collection );
    ICoreWebView2GetProcessExtendedInfosCompletedHandler_AddRef( handler );
    CALL_APPLICATION( ICoreWebView2GetProcessExtendedInfosCompletedHandler_Invoke( handler, SUCCEEDED(hr) ? S_OK : hr,
                                                                  SUCCEEDED(hr) ? collection : NULL ) );
    ICoreWebView2GetProcessExtendedInfosCompletedHandler_Release( handler );
    if (collection) ICoreWebView2ProcessExtendedInfoCollection_Release( collection );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE env_GetAutomationProviderForWindow( ICoreWebView2Environment15 *iface,
        HWND hwnd, IUnknown **provider )
{
    (void)iface;
    if (!provider) return E_POINTER;
    if (!IsWindow( hwnd )) return E_INVALIDARG;
    return automation_provider_create( hwnd, provider );
}

static HRESULT STDMETHODCALLTYPE env_CreateWebFileSystemFileHandle( ICoreWebView2Environment15 *iface,
        LPCWSTR path, COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION permission, ICoreWebView2FileSystemHandle **value )
{
    return fs_handle_create( path, COREWEBVIEW2_FILE_SYSTEM_HANDLE_KIND_FILE, permission, value );
}

static HRESULT STDMETHODCALLTYPE env_CreateWebFileSystemDirectoryHandle( ICoreWebView2Environment15 *iface,
        LPCWSTR path, COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION permission, ICoreWebView2FileSystemHandle **value )
{
    return fs_handle_create( path, COREWEBVIEW2_FILE_SYSTEM_HANDLE_KIND_DIRECTORY, permission, value );
}

static HRESULT STDMETHODCALLTYPE env_CreateObjectCollection( ICoreWebView2Environment15 *iface,
        UINT32 length, IUnknown **items, ICoreWebView2ObjectCollection **value )
{
    return object_collection_create( length, items, value );
}

static HRESULT STDMETHODCALLTYPE env_CreateFindOptions( ICoreWebView2Environment15 *iface,
        ICoreWebView2FindOptions **value )
{
    return find_options_create( value );
}

#include "main_vtbl.h"

struct host *environment_host( ICoreWebView2Environment *iface )
{
    return impl_from_ICoreWebView2Environment12( (ICoreWebView2Environment15 *)iface )->host;
}

static void environment_message_dispatch( struct environment *env, struct msg *msg );

/* A browser that is not ready within a minute does not start: end it, and the environment
 * fails as for a browser that exits while starting */
#define START_TIMER   1
#define START_TIMEOUT 60000

static void CALLBACK env_start_timeout( HWND hwnd, UINT msg, UINT_PTR id, DWORD time )
{
    struct environment *env = message_window_object( hwnd );

    KillTimer( hwnd, id );
    if (!env) return;
    if (env->starting && env->host)
    {
        ERR( "the browser did not start within %u seconds; ending it\n", START_TIMEOUT / 1000 );
        host_kill( env->host );
        /* its going is reported as for a crash, if this window still hears of it; the
         * reference held while starting goes now either way */
        env->starting = FALSE;
        ICoreWebView2Environment15_Release( &env->ICoreWebView2Environment12_iface );
    }
    ICoreWebView2Environment15_Release( &env->ICoreWebView2Environment12_iface );
}

/* The environment stays while its message is handled, whatever its handlers release: the
 * message window took a reference for it */
static void environment_message( void *context, struct msg *msg )
{
    struct environment *env = context;

    environment_message_dispatch( env, msg );
    ICoreWebView2Environment15_Release( &env->ICoreWebView2Environment12_iface );
}

static void environment_message_dispatch( struct environment *env, struct msg *msg )
{
    ICoreWebView2BrowserProcessExitedEventArgs *args = NULL;

    if (msg->type != WV2_READY && msg->type != WV2_PROCESS_FAILED) return;
    if (env->starting)
    {
        KillTimer( env->window, START_TIMER );
        env->starting = FALSE;
        /* held while starting; the message holds another */
        ICoreWebView2Environment15_Release( &env->ICoreWebView2Environment12_iface );
    }
    if (msg->type == WV2_READY)
    {
        TRACE( "environment %p ready\n", env );
        return;
    }
    TRACE( "environment %p browser process exited\n", env );
    if (SUCCEEDED(browser_process_exited_args_create( COREWEBVIEW2_BROWSER_PROCESS_EXIT_KIND_FAILED,
                                                       host_pid( env->host ), &args )))
    {
        event_invoke( &env->browser_process_exited, (IUnknown *)environment_iface( env ), (IUnknown *)args );
        ICoreWebView2BrowserProcessExitedEventArgs_Release( args );
    }
    event_invoke( &env->process_infos_changed, (IUnknown *)environment_iface( env ), NULL );
}

/* The folder of a user data folder left out: next to the executable, as WebView2 has
 * it, unless that can't be written, then in the local application data. */
static WCHAR *default_user_data_folder(void)
{
    WCHAR exe[MAX_PATH], path[MAX_PATH], *name, *ext;

    GetModuleFileNameW( NULL, exe, ARRAY_SIZE(exe) );
    name = wcsrchr( exe, '\\' ) ? wcsrchr( exe, '\\' ) + 1 : exe;
    if ((ext = wcsrchr( name, '.' ))) *ext = 0;
    if (FAILED(SHGetFolderPathW( NULL, CSIDL_LOCAL_APPDATA, NULL, 0, path ))) return NULL;
    wcscat( path, L"\\" );
    wcscat( path, name );
    wcscat( path, L".WebView2" );
    return wcsdup( path );
}

/* The build number of the .NET library, 4402 in 1.0.4402.50, if it is a module of the process: it is one in
 * .NET, not in .NET Framework */
static BOOL dotnet_library_build( UINT *build )
{
    static const WCHAR signature[] = L"VS_VERSION_INFO";
    HMODULE module = GetModuleHandleW( L"Microsoft.Web.WebView2.Core.dll" );
    const VS_FIXEDFILEINFO *info;
    HRSRC resource;
    const BYTE *data;

    if (!module || !(resource = FindResourceW( module, MAKEINTRESOURCEW(1), (const WCHAR *)RT_VERSION ))) return FALSE;
    if (SizeofResource( module, resource ) < 40 + sizeof(*info) ||
        !(data = LockResource( LoadResource( module, resource ) )) ||
        memcmp( data + 3 * sizeof(WORD), signature, sizeof(signature) )) return FALSE;
    info = (const VS_FIXEDFILEINFO *)(data + 40);
    if (info->dwSignature != VS_FFI_SIGNATURE) return FALSE;
    *build = HIWORD( info->dwFileVersionLS );
    return TRUE;
}

/* The library also tells its version as the browser version it is made for, 159.0.4402.50 for example, unless
 * the application sets another. That one is the oldest that is known to be right, and both have to say so;
 * without a version it counts as old. */
static BOOL options_await_tasks( ICoreWebView2EnvironmentOptions *options )
{
    WCHAR *version = NULL, value[8];
    UINT major, minor, build = 0, library;
    DWORD len = GetEnvironmentVariableW( L"WINE_WEBVIEW2_AWAIT_TASKS", value, ARRAY_SIZE(value) );

    if (len == 1 && (value[0] == '0' || value[0] == '1')) return value[0] == '1';
    if (!options || FAILED(ICoreWebView2EnvironmentOptions_get_TargetCompatibleBrowserVersion( options, &version )) ||
        !version) return FALSE;
    if (swscanf( version, L"%u.%u.%u", &major, &minor, &build ) != 3) build = 0;
    TRACE( "made for %s\n", debugstr_w( version ) );
    CoTaskMemFree( version );
    if (dotnet_library_build( &library ))
    {
        TRACE( "library build %u\n", library );
        if (library < build) build = library;
    }
    return build >= 4402;
}

HRESULT environment_create( const WCHAR *user_data_folder, const char *host_args, BOOL awaits_tasks,
                            ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *handler )
{
    IErrorInfo *record;
    struct environment *env;
    HRESULT hr;

    if (!(env = calloc( 1, sizeof(*env) ))) return E_OUTOFMEMORY;
    env->ICoreWebView2Environment12_iface.lpVtbl = &env_vtbl;
    env->ref = 1;
    env->awaits_tasks = awaits_tasks;
    event_list_init( &env->new_version_available );
    event_list_init( &env->process_infos_changed );
    event_list_init( &env->browser_process_exited );
    env->user_data_folder = user_data_folder && *user_data_folder ? wcsdup( user_data_folder ) : default_user_data_folder();
    if (!env->user_data_folder)
    {
        free( env );
        return E_OUTOFMEMORY;
    }
    SHCreateDirectoryExW( NULL, env->user_data_folder, NULL );
    if (!(env->window = message_window_create( environment_message, env, &env->ref )))
    {
        free( env->user_data_folder );
        free( env );
        return E_FAIL;
    }
    if (FAILED(hr = host_start( env->user_data_folder, host_args, env->window, &env->host )))
    {
        DestroyWindow( env->window );
        free( env->user_data_folder );
        free( env );
        return hr;
    }
    env->starting = TRUE;
    ICoreWebView2Environment15_AddRef( &env->ICoreWebView2Environment12_iface );   /* held while starting */
    SetTimer( env->window, START_TIMER, START_TIMEOUT, env_start_timeout );
    TRACE( "environment %p, user data %s\n", env, debugstr_w( env->user_data_folder ) );

    /* As WebView2 does: before the call returns, not when the browser has started, nor on the
     * next message. Applications go on in the same code as if they had the environment. What
     * needs the browser waits for it, and a browser that fails reaches the application
     * through its controllers and BrowserProcessExited. */
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler_AddRef( handler );
    record = error_record_take();
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler_Invoke( handler, S_OK, environment_iface( env ) );
    error_record_put_back( record );
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler_Release( handler );
    ICoreWebView2Environment15_Release( &env->ICoreWebView2Environment12_iface );   /* the handler took its own */
    return S_OK;
}

/* Host arguments for the environment options, one per line: the application's browser
 * switches that the engine knows, its language and its custom schemes. */
static BOOL host_arg_allowed( const WCHAR *arg )
{
    static const WCHAR *const reserved[] =
    {
        /* the host's own, and the profile folder, which the user data folder sets */
        L"--ipc-fd", L"--cache-path", L"--drive-c", L"--wv2-", L"--user-data-dir",
        L"--type", L"--ozone-platform", L"--remote-debugging-pipe",
    };
    unsigned int i;

    if (wcsncmp( arg, L"--", 2 ) || !arg[2]) return FALSE;
    for (i = 0; i < ARRAY_SIZE(reserved); i++)
    {
        size_t len = wcslen( reserved[i] );
        if (!wcsncmp( arg, reserved[i], len ) && (reserved[i][len - 1] == '-' || !arg[len] || arg[len] == '='))
            return FALSE;
    }
    return !wcschr( arg, '\n' );
}

static void host_args_add( char **buf, size_t *len, const WCHAR *arg )
{
    int size = WideCharToMultiByte( CP_UTF8, 0, arg, -1, NULL, 0, NULL, NULL );
    char *grown;

    if (size <= 1 || !(grown = realloc( *buf, *len + size + 1 ))) return;
    *buf = grown;
    WideCharToMultiByte( CP_UTF8, 0, arg, -1, *buf + *len, size, NULL, NULL );
    *len += size - 1;
    (*buf)[(*len)++] = '\n';
    (*buf)[*len] = 0;
}

/* Browser arguments from a command line, for the host: those it allows */
static void host_args_add_line( char **buf, size_t *len, const WCHAR *value )
{
    WCHAR *line, **argv;
    int argc = 0, i;

    /* CommandLineToArgvW takes the first argument as the program */
    if (!(line = malloc( (wcslen( value ) + 3) * sizeof(WCHAR) ))) return;
    wcscpy( line, L"x " );
    wcscat( line, value );
    if ((argv = CommandLineToArgvW( line, &argc )))
    {
        for (i = 1; i < argc; i++)
        {
            if (host_arg_allowed( argv[i] )) host_args_add( buf, len, argv[i] );
            else TRACE( "leaving out browser argument %s\n", debugstr_w( argv[i] ) );
        }
        LocalFree( argv );
    }
    free( line );
}

/* WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS, which takes the place of the options' arguments */
static WCHAR *env_browser_args(void)
{
    DWORD size = GetEnvironmentVariableW( L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", NULL, 0 );
    WCHAR *value;

    if (!size || !(value = malloc( size * sizeof(WCHAR) ))) return NULL;
    if (!GetEnvironmentVariableW( L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", value, size ))
    {
        free( value );
        return NULL;
    }
    return value;
}

/* The DPI pages are drawn at: the system's, also in an application that is not DPI aware, whose
 * windows Wine enlarges */
UINT page_dpi(void)
{
    DPI_AWARENESS_CONTEXT context = SetThreadDpiAwarenessContext( DPI_AWARENESS_CONTEXT_SYSTEM_AWARE );
    UINT dpi = GetDpiForSystem();
    if (context) SetThreadDpiAwarenessContext( context );
    return dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
}

/* A browser belongs to one process, and a process keeps the DPI it started with: one scale does.
 * An application's own argument counts. */
static void host_args_add_scale( char **buf, size_t *len )
{
    UINT dpi = page_dpi(), thousandths = MulDiv( dpi, 1000, USER_DEFAULT_SCREEN_DPI );
    WCHAR arg[64];
    if (dpi == USER_DEFAULT_SCREEN_DPI || (*buf && strstr( *buf, "--force-device-scale-factor" ))) return;
    swprintf( arg, ARRAY_SIZE(arg), L"--force-device-scale-factor=%u.%03u", thousandths / 1000, thousandths % 1000 );
    host_args_add( buf, len, arg );
}

static char *options_host_args( ICoreWebView2EnvironmentOptions *options )
{
    ICoreWebView2EnvironmentOptions4 *options4;
    char *buf = NULL;
    size_t len = 0;
    WCHAR *value = NULL, arg[512], *env_args = env_browser_args();
    BOOL from_env = env_args != NULL;

    if (env_args)
    {
        host_args_add_line( &buf, &len, env_args );
        free( env_args );
    }
    if (!options)
    {
        host_args_add_scale( &buf, &len );
        return buf;
    }
    if (!from_env && SUCCEEDED(ICoreWebView2EnvironmentOptions_get_AdditionalBrowserArguments( options, &value )) &&
        value)
    {
        host_args_add_line( &buf, &len, value );
        CoTaskMemFree( value );
    }
    value = NULL;
    if (SUCCEEDED(ICoreWebView2EnvironmentOptions_get_Language( options, &value )) && value && *value &&
        wcslen( value ) < 64 && !wcschr( value, '\n' ))
    {
        swprintf( arg, ARRAY_SIZE(arg), L"--lang=%s", value );
        host_args_add( &buf, &len, arg );
    }
    CoTaskMemFree( value );
    if (SUCCEEDED(ICoreWebView2EnvironmentOptions_QueryInterface( options, &IID_ICoreWebView2EnvironmentOptions4,
                                                                    (void **)&options4 )))
    {
        ICoreWebView2CustomSchemeRegistration **schemes = NULL;
        UINT32 count = 0, i;

        if (SUCCEEDED(ICoreWebView2EnvironmentOptions4_GetCustomSchemeRegistrations( options4, &count, &schemes )) && schemes)
        {
            for (i = 0; i < count; i++)
            {
                WCHAR *name = NULL;
                BOOL secure = FALSE, authority = FALSE;

                if (!schemes[i]) continue;
                if (SUCCEEDED(ICoreWebView2CustomSchemeRegistration_get_SchemeName( schemes[i], &name )) && name &&
                    *name && wcslen( name ) < 64 && !wcspbrk( name, L",\n" ))
                {
                    ICoreWebView2CustomSchemeRegistration_get_TreatAsSecure( schemes[i], &secure );
                    ICoreWebView2CustomSchemeRegistration_get_HasAuthorityComponent( schemes[i], &authority );
                    swprintf( arg, ARRAY_SIZE(arg), L"--wv2-scheme=%s,%d,%d", name, !!secure, !!authority );
                    host_args_add( &buf, &len, arg );
                }
                CoTaskMemFree( name );
                ICoreWebView2CustomSchemeRegistration_Release( schemes[i] );
            }
            CoTaskMemFree( schemes );
        }
        ICoreWebView2EnvironmentOptions4_Release( options4 );
    }
    {
        ICoreWebView2EnvironmentOptions8 *options8;
        COREWEBVIEW2_SCROLLBAR_STYLE style = COREWEBVIEW2_SCROLLBAR_STYLE_DEFAULT;
        if (SUCCEEDED(ICoreWebView2EnvironmentOptions_QueryInterface( options, &IID_ICoreWebView2EnvironmentOptions8,
                                                                        (void **)&options8 )))
        {
            ICoreWebView2EnvironmentOptions8_get_ScrollBarStyle( options8, &style );
            ICoreWebView2EnvironmentOptions8_Release( options8 );
        }
        if (style == COREWEBVIEW2_SCROLLBAR_STYLE_FLUENT_OVERLAY) host_args_add( &buf, &len, L"--wv2-overlay-scrollbars" );
    }
    host_args_add_scale( &buf, &len );
    if (buf) TRACE( "host arguments %s\n", debugstr_a( buf ) );
    return buf;
}

/* Exports */

HRESULT WINAPI CreateCoreWebView2EnvironmentWithOptions( const WCHAR *browser_folder, const WCHAR *user_data_folder,
        ICoreWebView2EnvironmentOptions *options, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *handler )
{
    char *args;
    HRESULT hr;

    TRACE( "browser folder %s, user data %s, options %p, handler %p\n", debugstr_w( browser_folder ),
           debugstr_w( user_data_folder ), options, handler );

    if (!handler) return E_POINTER;
    args = options_host_args( options );
    hr = environment_create( user_data_folder, args, options_await_tasks( options ), handler );
    free( args );
    return hr;
}

HRESULT WINAPI CreateCoreWebView2Environment( ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *handler )
{
    return CreateCoreWebView2EnvironmentWithOptions( NULL, NULL, NULL, handler );
}

HRESULT WINAPI GetAvailableCoreWebView2BrowserVersionString( const WCHAR *browser_folder, WCHAR **version )
{
    struct host_version_params params;
    char buf[64];

    TRACE( "browser folder %s, version %p\n", debugstr_w( browser_folder ), version );
    if (!version) return E_POINTER;
    *version = NULL;
    params.version = buf;
    params.size = sizeof(buf);
    if (WINE_UNIX_CALL( unix_host_version, &params )) return HRESULT_FROM_WIN32( ERROR_FILE_NOT_FOUND );
    if (!(*version = CoTaskMemAlloc( sizeof(buf) * sizeof(WCHAR) ))) return E_OUTOFMEMORY;
    MultiByteToWideChar( CP_UTF8, 0, buf, -1, *version, sizeof(buf) );
    return S_OK;
}

HRESULT WINAPI GetAvailableCoreWebView2BrowserVersionStringWithOptions( const WCHAR *browser_folder,
        ICoreWebView2EnvironmentOptions *options, WCHAR **version )
{
    TRACE( "browser folder %s, options %p, version %p\n", debugstr_w( browser_folder ), options, version );
    return GetAvailableCoreWebView2BrowserVersionString( browser_folder, version );
}

HRESULT WINAPI CompareBrowserVersions( const WCHAR *version1, const WCHAR *version2, int *result )
{
    const WCHAR *a = version1, *b = version2;

    TRACE( "%s, %s\n", debugstr_w( version1 ), debugstr_w( version2 ) );
    if (!a || !b || !result) return E_INVALIDARG;
    for (;;)
    {
        WCHAR *end_a, *end_b;
        unsigned long va = wcstoul( a, &end_a, 10 ), vb = wcstoul( b, &end_b, 10 );
        if (va != vb)
        {
            *result = va < vb ? -1 : 1;
            return S_OK;
        }
        if (*end_a != '.' && *end_b != '.') break;
        a = *end_a == '.' ? end_a + 1 : end_a;
        b = *end_b == '.' ? end_b + 1 : end_b;
    }
    *result = 0;
    return S_OK;
}

BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, void *reserved )
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls( instance );
        return !__wine_init_unix_call();
    }
    return TRUE;
}
