/*
 * WebView2 controller: the window the browser shows in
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

#include <math.h>

#include "private.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

struct controller
{
    ICoreWebView2Controller4 ICoreWebView2Controller4_iface;
    ICoreWebView2CompositionController5 composition_iface;
    LONG ref;
    DWORD thread;       /* the thread it is used on: the one that created it */
    ICoreWebView2Environment *env;
    struct host *host;
    UINT view;
    HWND parent;
    HWND window;            /* the child window the browser shows in */
    HWND message_window;
    RECT bounds;
    BOOL visible;
    BOOL closed;
    double zoom;
    double rasterization_scale;
    BOOL detect_scale_changes;
    BOOL own_scale;         /* the application set the rasterization scale, and it counts */
    double drawn_scale;     /* the last factor sent with WV2_SET_SCALE */
    WCHAR *profile_name;
    WCHAR *script_locale;
    BOOL in_private;
    COREWEBVIEW2_BOUNDS_MODE bounds_mode;
    COREWEBVIEW2_COLOR background;
    BOOL allow_external_drop;
    DWORD keyboard_time;    /* when and how often the page was given the keyboard back */
    UINT keyboard_count;
    UINT focus_checks;      /* how often to look yet, in quick succession, whether the page has the keyboard */
    BOOL focus_pending;     /* the page has not been given the focus yet */
    BOOL leave_pending;     /* LEAVE_TIMER runs */
    BOOL has_focus;         /* the host window has the Win32 focus */
    BOOL focus_reported;    /* GotFocus raised last, rather than LostFocus */
    BOOL is_composition;
    BOOL allow_host_input_processing;   /* ICoreWebView2ControllerOptions4 */
    IUnknown *root_visual;
    HCURSOR cursor;
    UINT32 system_cursor_id;
    struct webview *webview;
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *created_handler;
    ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *composition_created_handler;
    struct event_list zoom_factor_changed;
    struct event_list move_focus_requested;
    struct event_list got_focus;
    struct event_list lost_focus;
    struct event_list accelerator_key_pressed;
    struct event_list rasterization_scale_changed;
    struct event_list cursor_changed;
    struct event_list non_client_region_changed;
};

static inline struct controller *impl_from_ICoreWebView2Controller4( ICoreWebView2Controller4 *iface )
{
    return CONTAINING_RECORD( iface, struct controller, ICoreWebView2Controller4_iface );
}

static inline struct controller *impl_from_ICoreWebView2CompositionController4(
        ICoreWebView2CompositionController5 *iface )
{
    return CONTAINING_RECORD( iface, struct controller, composition_iface );
}

HWND controller_window( struct controller *controller )
{
    return controller->window;
}

void controller_get_profile_options( struct controller *controller, const WCHAR **name, const WCHAR **script_locale,
                                     BOOL *in_private )
{
    if (name) *name = controller->profile_name ? controller->profile_name : L"Default";
    if (script_locale) *script_locale = controller->script_locale ? controller->script_locale : L"";
    if (in_private) *in_private = controller->in_private;
}

static IUnknown *controller_sender( struct controller *controller )
{
    return (IUnknown *)&controller->ICoreWebView2Controller4_iface;
}

static void send_simple( struct controller *controller, UINT type )
{
    struct msg_writer w;
    if (controller->closed) return;
    msg_start( &w, type, controller->view, 0 );
    host_send( controller->host, &w );
}

#define FOCUS_TIMER 1
#define LEAVE_TIMER 2
#define SCALE_TIMER 3

static void controller_check_scale( struct controller *controller );

static BOOL in_menu(void)
{
    GUITHREADINFO info = { sizeof(info) };
    return GetGUIThreadInfo( 0, &info ) &&
           (info.flags & (GUI_INMENUMODE | GUI_SYSTEMMENUMODE | GUI_POPUPMENUMODE | GUI_INMOVESIZE));
}

/* Whether the window the WebView is in is the active one: for Windows that is the first that is not
 * a child, also when it has a parent */
static BOOL in_foreground( struct controller *controller )
{
    HWND active = GetForegroundWindow(), hwnd = controller->window;

    while (hwnd && (GetWindowLongW( hwnd, GWL_STYLE ) & WS_CHILD)) hwnd = GetAncestor( hwnd, GA_PARENT );
    return active && (active == hwnd || active == GetAncestor( controller->window, GA_ROOT ));
}

/* While the WebView has the focus, the page is to have the X keyboard focus, not the application's
 * window it is in. Only while that is the active one: the window manager would activate it, although
 * the user, or the application itself, has gone on to another. */
static void controller_take_keyboard( struct controller *controller )
{
    struct msg_writer w;

    if (controller->closed || !controller->window || GetFocus() != controller->window ||
        !in_foreground( controller )) return;
    if (controller->focus_pending)
    {
        controller->focus_pending = FALSE;
        send_simple( controller, WV2_FOCUS );
    }
    /* a menu gets its keys through the application's window */
    if (in_menu()) return;
    msg_start( &w, WV2_FOCUS, controller->view, 0 );
    msg_add_int( &w, 1 );
    host_send( controller->host, &w );
}

/* and when something else has the focus, its window */
static void controller_leave_keyboard( struct controller *controller, HWND focus )
{
    HWND root = GetAncestor( focus, GA_ROOT );
    struct msg_writer w;
    char xid[32];

    if (controller->closed) return;
    sprintf( xid, "%lu", (unsigned long)(UINT_PTR)GetPropW( root, L"__wine_x11_whole_window" ) );
    msg_start( &w, WV2_UNFOCUS, controller->view, 0 );
    msg_add_str( &w, xid );
    host_send( controller->host, &w );
}

/* The window the browser shows in */

static LRESULT host_window_message( struct controller *controller, HWND hwnd, UINT msg, WPARAM wparam,
                                    LPARAM lparam )
{
    switch (msg)
    {
    /* GotFocus and LostFocus come later, as the browser process raises them: never
     * from inside the call that moved the focus, MoveFocus or SetFocus */
    case WM_SETFOCUS:
        if (!controller) break;
        controller->focus_pending = TRUE;   /* when it is clear that the focus stays */
        controller->has_focus = TRUE;
        /* the X keyboard focus moves later: Wine may still give it to the application's window, or that
         * is not on the screen yet, for however long */
        controller->focus_checks = 10;
        SetTimer( hwnd, FOCUS_TIMER, 100, NULL );
        PostMessageW( hwnd, WM_WV2_FOCUS_CHANGED, 0, 0 );
        return 0;
    case WM_TIMER:
        if (controller && wparam == LEAVE_TIMER)
        {
            KillTimer( hwnd, LEAVE_TIMER );
            controller->leave_pending = FALSE;
            if (GetFocus() != hwnd) controller_leave_keyboard( controller, GetFocus() );
            return 0;
        }
        if (controller && wparam == SCALE_TIMER)
        {
            controller_check_scale( controller );
            return 0;
        }
        if (!controller || wparam != FOCUS_TIMER) break;
        if (GetFocus() != hwnd) KillTimer( hwnd, FOCUS_TIMER );
        else if (controller->focus_checks && !--controller->focus_checks) SetTimer( hwnd, FOCUS_TIMER, 500, NULL );
        controller_take_keyboard( controller );
        return 0;
    case WM_KILLFOCUS:
        if (!controller) break;
        controller->has_focus = controller->focus_pending = FALSE;
        KillTimer( hwnd, FOCUS_TIMER );
        /* (when another window gets it, the window manager sees to that) */
        if (wparam && GetAncestor( (HWND)wparam, GA_ROOT ) == GetAncestor( hwnd, GA_ROOT ))
            controller_leave_keyboard( controller, (HWND)wparam );
        PostMessageW( hwnd, WM_WV2_FOCUS_CHANGED, 0, 0 );
        return 0;
    case WM_WV2_MOVE_FOCUS:
    {
        HWND focus = GetFocus();
        if (!controller || controller->closed) return 0;
        if (focus == hwnd)
        {
            controller->focus_pending = TRUE;
            controller_take_keyboard( controller );
        }
        /* unless the focus went somewhere else in the meantime */
        else if (focus == (HWND)lparam || focus == GetParent( hwnd )) SetFocus( hwnd );
        return 0;
    }
    case WM_WV2_CHECK_SCALE:
        if (controller) controller_check_scale( controller );
        return 0;
    case WM_WV2_FOCUS_CHANGED:
        if (controller && controller->focus_pending) controller_take_keyboard( controller );
        if (!controller || controller->closed || controller->has_focus == controller->focus_reported) return 0;
        controller->focus_reported = controller->has_focus;
        event_invoke( controller->has_focus ? &controller->got_focus : &controller->lost_focus,
                      controller_sender( controller ), NULL );
        return 0;
    case WM_ERASEBKGND:
        return 1;   /* the browser draws all of it */
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        BeginPaint( hwnd, &ps );
        EndPaint( hwnd, &ps );
        return 0;
    }
    }
    return DefWindowProcW( hwnd, msg, wparam, lparam );
}

/* The controller may be released on another thread meanwhile: it stays while its window
 * handles a message, unless it is already going */
static LRESULT CALLBACK host_window_proc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam )
{
    struct controller *controller;
    LRESULT ret;

    message_lock();
    controller = (struct controller *)GetWindowLongPtrW( hwnd, GWLP_USERDATA );
    if (controller && !object_try_ref( &controller->ref )) controller = NULL;
    message_unlock();
    ret = host_window_message( controller, hwnd, msg, wparam, lparam );
    if (controller) ICoreWebView2Controller4_Release( &controller->ICoreWebView2Controller4_iface );
    return ret;
}

static HWND create_host_window( HWND parent, const RECT *rect, DWORD ex_style )
{
    static const WCHAR class_name[] = L"WineWebView2Host";
    static BOOL registered;
    WNDCLASSW wc = {0};

    if (!registered)
    {
        wc.lpfnWndProc = host_window_proc;
        wc.hInstance = GetModuleHandleW( L"webview2loader.dll" );
        wc.hCursor = LoadCursorW( NULL, (const WCHAR *)IDC_ARROW );
        wc.lpszClassName = class_name;
        RegisterClassW( &wc );
        registered = TRUE;
    }
    return CreateWindowExW( ex_style, class_name, NULL, WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                            rect->left, rect->top, rect->right - rect->left, rect->bottom - rect->top,
                            parent, NULL, GetModuleHandleW( L"webview2loader.dll" ), NULL );
}

/* Wine with the native-child winex11 patch gives this child an X window when it has
 * __wine_x11_native_child. Wine 12 runtime patch series instead creates an X window
 * for layered child windows; fall back to WS_EX_LAYERED when the direct property was
 * not honoured so the loader can be installed into those runtimes as well. */
static UINT_PTR prepare_browser_xwindow( struct controller *controller, const RECT *rect )
{
    UINT_PTR xid;

    if (!(controller->window = create_host_window( controller->parent, rect, 0 ))) return 0;
    SetWindowLongPtrW( controller->window, GWLP_USERDATA, (LONG_PTR)controller );
    SetPropW( controller->window, L"__wine_x11_native_child", (HANDLE)1 );
    ShowWindow( controller->window, SW_SHOWNA );
    if ((xid = (UINT_PTR)GetPropW( controller->window, L"__wine_x11_whole_window" ))) return xid;

    DestroyWindow( controller->window );
    controller->window = create_host_window( controller->parent, rect, WS_EX_LAYERED );
    if (!controller->window) return 0;
    SetWindowLongPtrW( controller->window, GWLP_USERDATA, (LONG_PTR)controller );
    SetPropW( controller->window, L"__wine_x11_native_child", (HANDLE)1 );
    /* layered windows are only mapped once their attributes are set */
    SetLayeredWindowAttributes( controller->window, 0, 255, LWA_ALPHA );
    ShowWindow( controller->window, SW_SHOWNA );
    return (UINT_PTR)GetPropW( controller->window, L"__wine_x11_whole_window" );
}

/* Events from the host */

void controller_got_focus( struct controller *controller )
{
    /* the user clicked in the browser: the focus is in our window as far as Win32 knows */
    if (GetFocus() != controller->window) SetFocus( controller->window );
    else controller_take_keyboard( controller );
}

/* The X window of the application took the keyboard from the page, as it does when the window manager
 * activates it */
static void controller_keyboard_gone( struct controller *controller )
{
    DWORD now = GetTickCount();

    /* should something else insist on it, let it have it */
    if (now - controller->keyboard_time > 1000)
    {
        controller->keyboard_time = now;
        controller->keyboard_count = 0;
    }
    if (++controller->keyboard_count <= 5) controller_take_keyboard( controller );
}

/* browser_key: whether the browser may use the key, if the application did not handle it */
BOOL controller_accelerator_key( struct controller *controller, const struct msg *msg, BOOL *browser_key )
{
    ICoreWebView2AcceleratorKeyPressedEventArgs *args;
    BOOL handled = FALSE, down = msg_int( msg, 0 ) != 0;
    INT64 key = msg_int( msg, 1 ), modifiers = msg_int( msg, 2 );

    *browser_key = controller->webview && webview_browser_accelerators( controller->webview );
    if (event_has_handlers( &controller->accelerator_key_pressed ) &&
        (args = accelerator_args_create( msg_int( msg, 0 ), key, modifiers, msg_int( msg, 3 ), *browser_key )))
    {
        event_invoke( &controller->accelerator_key_pressed, controller_sender( controller ), (IUnknown *)args );
        handled = accelerator_args_handled( args, browser_key );
        ICoreWebView2AcceleratorKeyPressedEventArgs_Release( args );
    }
    if (handled) return TRUE;
    /* Ctrl+S is the browser's Save As, as in Edge */
    if (key == 'S' && modifiers == WV2_MOD_CONTROL && controller->webview && *browser_key)
    {
        if (down) webview_save_as_key( controller->webview );
        return TRUE;
    }
    return FALSE;
}

static void controller_message_dispatch( struct controller *controller, struct msg *msg );

HWND controller_message_window( struct controller *controller )
{
    return controller->message_window;
}

/* A message for the controller or its WebView. The application may release its last
 * reference in an event handler: the controller (and the WebView it holds) stays until the
 * message is handled, with the reference the message window took. */
static void controller_message( void *context, struct msg *msg )
{
    struct controller *controller = context;   /* with a reference from the message window */

    controller_message_dispatch( controller, msg );
    ICoreWebView2Controller4_Release( &controller->ICoreWebView2Controller4_iface );
}

static void controller_message_dispatch( struct controller *controller, struct msg *msg )
{
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *handler;
    struct msg_writer w;

    if (msg->type == WV2_LOADER_CLOSED)
    {
        webview_fail_pending( controller->webview );
        return;
    }
    /* after Close no more events: answer what the browser waits for, drop the rest */
    if (controller->closed && msg->type != WV2_CREATED)
    {
        host_reply_default( controller->host, msg );
        return;
    }

    switch (msg->type)
    {
    case WV2_CREATED:
        /* Wine does not tell a window that its DPI changed */
        if (controller->window) SetTimer( controller->window, SCALE_TIMER, 500, NULL );
        controller_check_scale( controller );
        if (controller->is_composition)
        {
            ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *comp_handler =
                    controller->composition_created_handler;
            if (!comp_handler) return;
            controller->composition_created_handler = NULL;
            message_delivered();
            TRACE( "composition controller %p created\n", controller );
            controller->webview = webview_create( controller, controller->env, controller->host, controller->view );
            if (!controller->webview)
                ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler_Invoke( comp_handler, E_OUTOFMEMORY, NULL );
            else
                ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler_Invoke( comp_handler, S_OK,
                        (ICoreWebView2CompositionController *)&controller->composition_iface );
            ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler_Release( comp_handler );
            ICoreWebView2Controller4_Release( &controller->ICoreWebView2Controller4_iface );
            return;
        }
        if (!(handler = controller->created_handler)) return;
        controller->created_handler = NULL;
        message_delivered();
        TRACE( "controller %p created\n", controller );
        controller->webview = webview_create( controller, controller->env, controller->host, controller->view );
        if (!controller->webview)
        {
            ICoreWebView2CreateCoreWebView2ControllerCompletedHandler_Invoke( handler, E_OUTOFMEMORY, NULL );
        }
        else
        {
            ICoreWebView2CreateCoreWebView2ControllerCompletedHandler_Invoke( handler, S_OK,
                    (ICoreWebView2Controller *)&controller->ICoreWebView2Controller4_iface );
        }
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler_Release( handler );
        ICoreWebView2Controller4_Release( &controller->ICoreWebView2Controller4_iface );  /* held while creating */
        return;
    case WV2_PROCESS_FAILED:
        if (controller->is_composition && controller->composition_created_handler)
        {
            ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *comp_handler =
                    controller->composition_created_handler;
            controller->composition_created_handler = NULL;
            message_delivered();
            ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler_Invoke( comp_handler, E_FAIL, NULL );
            ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler_Release( comp_handler );
            ICoreWebView2Controller4_Release( &controller->ICoreWebView2Controller4_iface );
            return;
        }
        if ((handler = controller->created_handler))
        {
            controller->created_handler = NULL;
            message_delivered();
            ICoreWebView2CreateCoreWebView2ControllerCompletedHandler_Invoke( handler, E_FAIL, NULL );
            ICoreWebView2CreateCoreWebView2ControllerCompletedHandler_Release( handler );
            ICoreWebView2Controller4_Release( &controller->ICoreWebView2Controller4_iface );
            return;
        }
        break;
    case WV2_GOT_FOCUS:
        if (!msg_int( msg, 0 )) controller_got_focus( controller );
        /* Nobody asked for that, or something else got the focus meanwhile: the page is not to keep
         * the keyboard, unless a click comes that is still on its way */
        else if (controller->window && GetFocus() != controller->window)
        {
            if (!controller->leave_pending) SetTimer( controller->window, LEAVE_TIMER, 100, NULL );
            controller->leave_pending = TRUE;
        }
        return;
    case WV2_KEYBOARD_GONE:
        controller_keyboard_gone( controller );
        return;
    case WV2_TAKE_FOCUS:
    {
        ICoreWebView2MoveFocusRequestedEventArgs *args = NULL;
        COREWEBVIEW2_MOVE_FOCUS_REASON reason = msg_int( msg, 0 ) ?
                COREWEBVIEW2_MOVE_FOCUS_REASON_NEXT : COREWEBVIEW2_MOVE_FOCUS_REASON_PREVIOUS;
        if (SUCCEEDED(move_focus_args_create( reason, &args )))
        {
            event_invoke( &controller->move_focus_requested, controller_sender( controller ), (IUnknown *)args );
            move_focus_args_handled( args );
            ICoreWebView2MoveFocusRequestedEventArgs_Release( args );
        }
        return;
    }
    case WV2_ZOOM_CHANGED:
    {
        char *text = msg_str( msg, 0 );
        double zoom = text ? strtod( text, NULL ) : 0;
        free( text );
        if (zoom <= 0 || zoom == controller->zoom) return;
        controller->zoom = zoom;
        event_invoke( &controller->zoom_factor_changed, controller_sender( controller ), NULL );
        return;
    }
    case WV2_ACCELERATOR_KEY:
    {
        BOOL browser_key;
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, controller_accelerator_key( controller, msg, &browser_key ) );
        msg_add_int( &w, browser_key );
        host_send( controller->host, &w );
        return;
    }
    }
    if (controller->webview) webview_handle_message( controller->webview, msg );
    else if (msg->req) host_reply_default( controller->host, msg );   /* the browser may wait for it */
}

/* ICoreWebView2Controller4 */

static HRESULT STDMETHODCALLTYPE controller_QueryInterface( ICoreWebView2Controller4 *iface, REFIID iid, void **out )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );

    if (IsEqualIID( iid, &IID_IUnknown ) || IsEqualIID( iid, &IID_ICoreWebView2Controller ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Controller2 ) || IsEqualIID( iid, &IID_ICoreWebView2Controller3 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Controller4 ))
    {
        *out = &controller->ICoreWebView2Controller4_iface;
        ICoreWebView2Controller4_AddRef( iface );
        return S_OK;
    }
    if (controller->is_composition &&
        (IsEqualIID( iid, &IID_ICoreWebView2CompositionController ) ||
         IsEqualIID( iid, &IID_ICoreWebView2CompositionController2 ) ||
         IsEqualIID( iid, &IID_ICoreWebView2CompositionController3 ) ||
         IsEqualIID( iid, &IID_ICoreWebView2CompositionController4 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2CompositionController5 )))
    {
        *out = &controller->composition_iface;
        ICoreWebView2Controller4_AddRef( iface );
        return S_OK;
    }
    WARN( "%s not implemented\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE controller_AddRef( ICoreWebView2Controller4 *iface )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    ULONG ref = InterlockedIncrement( &controller->ref );
    TRACE( "%p increasing refcount to %lu\n", controller, ref );
    return ref;
}

static void controller_clear_events( struct controller *controller )
{
    event_list_clear( &controller->zoom_factor_changed );
    event_list_clear( &controller->move_focus_requested );
    event_list_clear( &controller->got_focus );
    event_list_clear( &controller->lost_focus );
    event_list_clear( &controller->accelerator_key_pressed );
    event_list_clear( &controller->rasterization_scale_changed );
    event_list_clear( &controller->cursor_changed );
    event_list_clear( &controller->non_client_region_changed );
}

static void controller_close( struct controller *controller )
{
    if (controller->closed) return;
    send_simple( controller, WV2_CLOSE );
    controller->closed = TRUE;
    host_unregister_view( controller->host, controller->view );
    if (controller->webview) webview_close( controller->webview );
    if (controller->window)
    {
        message_lock();
        SetWindowLongPtrW( controller->window, GWLP_USERDATA, 0 );
        message_unlock();
        /* only its own thread can destroy it; from another, it is asked to close */
        if (GetWindowThreadProcessId( controller->window, NULL ) == GetCurrentThreadId())
            DestroyWindow( controller->window );
        else
            PostMessageW( controller->window, WM_CLOSE, 0, 0 );
        controller->window = NULL;
    }
    /* the WebView lets go of the application's handlers, and its pending calls fail (later, not
       from inside Close, but for scripts) */
    controller_clear_events( controller );
    if (controller->message_window && controller->ref)  /* not from the final Release */
    {
        struct msg *msg = calloc( 1, sizeof(*msg) );
        if (msg)
        {
            msg->type = WV2_LOADER_CLOSED;
            msg->view = controller->view;
            if (!PostMessageW( controller->message_window, WM_WV2_MESSAGE, 0, (LPARAM)msg )) free( msg );
        }
    }
    if (controller->webview && controller->ref && controller->message_window &&
        GetWindowThreadProcessId( controller->message_window, NULL ) == GetCurrentThreadId())
    {
        ICoreWebView2Controller4_AddRef( &controller->ICoreWebView2Controller4_iface );
        webview_end_scripts( controller->webview );
        ICoreWebView2Controller4_Release( &controller->ICoreWebView2Controller4_iface );
    }
}

static ULONG STDMETHODCALLTYPE controller_Release( ICoreWebView2Controller4 *iface )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    ULONG ref = InterlockedDecrement( &controller->ref );

    TRACE( "%p decreasing refcount to %lu\n", controller, ref );
    if (!ref)
    {
        /* first, so that messages handled while it goes (an event handler may pump them)
         * do not reach it again */
        message_window_detach( controller->message_window, controller->host );
        controller_close( controller );
        if (controller->created_handler)
            ICoreWebView2CreateCoreWebView2ControllerCompletedHandler_Release( controller->created_handler );
        if (controller->composition_created_handler)
            ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler_Release( controller->composition_created_handler );
        if (controller->root_visual) IUnknown_Release( controller->root_visual );
        webview_fail_pending( controller->webview );
        webview_detach_controller( controller->webview );
        if (controller->webview) ICoreWebView2_Release( webview_iface( controller->webview ) );
        message_window_destroy( controller->message_window, controller->host );
        controller_clear_events( controller );
        host_release( controller->host );
        ICoreWebView2Environment_Release( controller->env );
        free( controller->profile_name );
        free( controller->script_locale );
        free( controller );
    }
    return ref;
}

static HRESULT STDMETHODCALLTYPE controller_get_IsVisible( ICoreWebView2Controller4 *iface, BOOL *value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    if (!value) return E_POINTER;
    *value = controller->visible;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_put_IsVisible( ICoreWebView2Controller4 *iface, BOOL value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );

    TRACE( "iface %p, value %d\n", iface, value );
    controller->visible = !!value;
    if (controller->window) ShowWindow( controller->window, value ? SW_SHOWNA : SW_HIDE );
    if (controller->webview) webview_set_visible( controller->webview, controller->visible );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_get_Bounds( ICoreWebView2Controller4 *iface, RECT *value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    if (!value) return E_POINTER;
    *value = controller->bounds;
    return S_OK;
}

/* The bounds in the application's pixels; it may give them in units of the page */
static RECT pixel_bounds( struct controller *controller )
{
    RECT rect = controller->bounds;
    if (controller->bounds_mode == COREWEBVIEW2_BOUNDS_MODE_USE_RASTERIZATION_SCALE)
    {
        double scale = min( controller->rasterization_scale, 100.0 );
        rect.left = lround( rect.left * scale );
        rect.top = lround( rect.top * scale );
        rect.right = lround( rect.right * scale );
        rect.bottom = lround( rect.bottom * scale );
    }
    return rect;
}

static void controller_place_window( struct controller *controller )
{
    RECT rect = pixel_bounds( controller );
    if (controller->window)
        SetWindowPos( controller->window, NULL, rect.left, rect.top, max( 0, rect.right - rect.left ),
                      max( 0, rect.bottom - rect.top ), SWP_NOZORDER | SWP_NOACTIVATE );
}

static HRESULT STDMETHODCALLTYPE controller_put_Bounds( ICoreWebView2Controller4 *iface, RECT value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );

    TRACE( "iface %p, bounds %s\n", iface, wine_dbgstr_rect( &value ) );
    controller->bounds = value;
    controller_place_window( controller );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_get_ZoomFactor( ICoreWebView2Controller4 *iface, double *value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    if (!value) return E_POINTER;
    *value = controller->zoom;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_put_ZoomFactor( ICoreWebView2Controller4 *iface, double value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    struct msg_writer w;
    char level[64];

    TRACE( "iface %p, value %f\n", iface, value );
    if (value <= 0) return E_INVALIDARG;
    /* also the factor it has: the user may have set that one, and now it is the application's */
    controller->zoom = value;
    /* Chromium zoom levels are powers of 1.2 */
    sprintf( level, "%.6f", log( value ) / log( 1.2 ) );
    msg_start( &w, WV2_SET_ZOOM, controller->view, 0 );
    msg_add_str( &w, level );
    host_send( controller->host, &w );   /* answers with WV2_ZOOM_CHANGED if it is out of range */
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_add_ZoomFactorChanged( ICoreWebView2Controller4 *iface,
        ICoreWebView2ZoomFactorChangedEventHandler *handler, EventRegistrationToken *token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_add( &controller->zoom_factor_changed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE controller_remove_ZoomFactorChanged( ICoreWebView2Controller4 *iface,
        EventRegistrationToken token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_remove( &controller->zoom_factor_changed, token );
}

static HRESULT STDMETHODCALLTYPE controller_SetBoundsAndZoomFactor( ICoreWebView2Controller4 *iface, RECT bounds,
        double zoom )
{
    controller_put_Bounds( iface, bounds );
    return controller_put_ZoomFactor( iface, zoom );
}

static HRESULT STDMETHODCALLTYPE controller_MoveFocus( ICoreWebView2Controller4 *iface,
        COREWEBVIEW2_MOVE_FOCUS_REASON reason )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );

    TRACE( "iface %p, reason %d\n", iface, reason );
    if (!controller->window) return E_FAIL;
    /* later, as the browser process does it: callers move the focus from their
     * WM_SETFOCUS, like the WPF control, and aren't ready for it to move again */
    PostMessageW( controller->window, WM_WV2_MOVE_FOCUS, 0, (LPARAM)GetFocus() );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_add_MoveFocusRequested( ICoreWebView2Controller4 *iface,
        ICoreWebView2MoveFocusRequestedEventHandler *handler, EventRegistrationToken *token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_add( &controller->move_focus_requested, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE controller_remove_MoveFocusRequested( ICoreWebView2Controller4 *iface,
        EventRegistrationToken token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_remove( &controller->move_focus_requested, token );
}

static HRESULT STDMETHODCALLTYPE controller_add_GotFocus( ICoreWebView2Controller4 *iface,
        ICoreWebView2FocusChangedEventHandler *handler, EventRegistrationToken *token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_add( &controller->got_focus, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE controller_remove_GotFocus( ICoreWebView2Controller4 *iface,
        EventRegistrationToken token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_remove( &controller->got_focus, token );
}

static HRESULT STDMETHODCALLTYPE controller_add_LostFocus( ICoreWebView2Controller4 *iface,
        ICoreWebView2FocusChangedEventHandler *handler, EventRegistrationToken *token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_add( &controller->lost_focus, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE controller_remove_LostFocus( ICoreWebView2Controller4 *iface,
        EventRegistrationToken token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_remove( &controller->lost_focus, token );
}

static HRESULT STDMETHODCALLTYPE controller_add_AcceleratorKeyPressed( ICoreWebView2Controller4 *iface,
        ICoreWebView2AcceleratorKeyPressedEventHandler *handler, EventRegistrationToken *token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_add( &controller->accelerator_key_pressed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE controller_remove_AcceleratorKeyPressed( ICoreWebView2Controller4 *iface,
        EventRegistrationToken token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_remove( &controller->accelerator_key_pressed, token );
}

static HRESULT STDMETHODCALLTYPE controller_get_ParentWindow( ICoreWebView2Controller4 *iface, HWND *value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    if (!value) return E_POINTER;
    *value = controller->parent;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_put_ParentWindow( ICoreWebView2Controller4 *iface, HWND value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );

    TRACE( "iface %p, parent %p\n", iface, value );
    if (!IsWindow( value )) return E_INVALIDARG;
    controller->parent = value;
    if (controller->window) SetParent( controller->window, value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_NotifyParentWindowPositionChanged( ICoreWebView2Controller4 *iface )
{
    return S_OK;   /* the X window moves with its parent */
}

static HRESULT STDMETHODCALLTYPE controller_Close( ICoreWebView2Controller4 *iface )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );

    TRACE( "iface %p\n", iface );
    controller_close( controller );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_get_CoreWebView2( ICoreWebView2Controller4 *iface, ICoreWebView2 **value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );

    if (!value) return E_POINTER;
    if (controller->closed || !controller->webview) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    *value = webview_iface( controller->webview );
    ICoreWebView2_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_get_DefaultBackgroundColor( ICoreWebView2Controller4 *iface,
        COREWEBVIEW2_COLOR *value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    if (!value) return E_POINTER;
    *value = controller->background;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_put_DefaultBackgroundColor( ICoreWebView2Controller4 *iface,
        COREWEBVIEW2_COLOR value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    struct msg_writer w;

    controller->background = value;
    msg_start( &w, WV2_SET_BACKGROUND, controller->view, 0 );
    msg_add_int( &w, ((UINT)value.A << 24) | ((UINT)value.R << 16) | ((UINT)value.G << 8) | value.B );
    host_send( controller->host, &w );
    return S_OK;
}

/* The DPI the application counts its pixels in */
UINT controller_dpi( struct controller *controller )
{
    UINT dpi = GetDpiForWindow( controller->parent );
    return dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
}

static HRESULT STDMETHODCALLTYPE controller_get_RasterizationScale( ICoreWebView2Controller4 *iface, double *value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    if (!value) return E_POINTER;
    *value = controller->rasterization_scale;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_put_RasterizationScale( ICoreWebView2Controller4 *iface, double value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );

    TRACE( "iface %p, value %f\n", iface, value );
    if (!(value > 0) || !isfinite( value )) return E_INVALIDARG;
    controller->rasterization_scale = value;
    controller->own_scale = TRUE;   /* should detection be turned off before the check below */
    if (controller->detect_scale_changes)
    {
        /* it reads back until the monitor's one counts again, which raises the event */
        if (controller->window) PostMessageW( controller->window, WM_WV2_CHECK_SCALE, 0, 0 );
        return S_OK;
    }
    if (controller->bounds_mode == COREWEBVIEW2_BOUNDS_MODE_USE_RASTERIZATION_SCALE) controller_place_window( controller );
    controller_check_scale( controller );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_get_ShouldDetectMonitorScaleChanges( ICoreWebView2Controller4 *iface,
        BOOL *value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    if (!value) return E_POINTER;
    *value = controller->detect_scale_changes;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_put_ShouldDetectMonitorScaleChanges( ICoreWebView2Controller4 *iface,
        BOOL value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    controller->detect_scale_changes = !!value;
    if (controller->window) PostMessageW( controller->window, WM_WV2_CHECK_SCALE, 0, 0 );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_add_RasterizationScaleChanged( ICoreWebView2Controller4 *iface,
        ICoreWebView2RasterizationScaleChangedEventHandler *handler, EventRegistrationToken *token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_add( &controller->rasterization_scale_changed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE controller_remove_RasterizationScaleChanged( ICoreWebView2Controller4 *iface,
        EventRegistrationToken token )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    return event_remove( &controller->rasterization_scale_changed, token );
}

static HRESULT STDMETHODCALLTYPE controller_get_BoundsMode( ICoreWebView2Controller4 *iface,
        COREWEBVIEW2_BOUNDS_MODE *value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    if (!value) return E_POINTER;
    *value = controller->bounds_mode;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_put_BoundsMode( ICoreWebView2Controller4 *iface,
        COREWEBVIEW2_BOUNDS_MODE value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    controller->bounds_mode = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_get_AllowExternalDrop( ICoreWebView2Controller4 *iface, BOOL *value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    if (!value) return E_POINTER;
    *value = controller->allow_external_drop;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_put_AllowExternalDrop( ICoreWebView2Controller4 *iface, BOOL value )
{
    struct controller *controller = impl_from_ICoreWebView2Controller4( iface );
    controller->allow_external_drop = !!value;
    return S_OK;
}

/* As in WebView2, a controller is used on the thread that created it */
static BOOL controller_wrong_thread( ICoreWebView2Controller4 *iface )
{
    return impl_from_ICoreWebView2Controller4( iface )->thread != GetCurrentThreadId();
}

static BOOL composition_wrong_thread( ICoreWebView2CompositionController5 *iface )
{
    return impl_from_ICoreWebView2CompositionController4( iface )->thread != GetCurrentThreadId();
}

#include "controller_vtbl.h"

/* ICoreWebView2CompositionController5 */

static HRESULT STDMETHODCALLTYPE composition_QueryInterface( ICoreWebView2CompositionController5 *iface,
        REFIID iid, void **out )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );

    if (!out) return E_POINTER;
    if (IsEqualIID( iid, &IID_IUnknown ) || IsEqualIID( iid, &IID_ICoreWebView2Controller ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Controller2 ) || IsEqualIID( iid, &IID_ICoreWebView2Controller3 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Controller4 ))
    {
        *out = &controller->ICoreWebView2Controller4_iface;
        InterlockedIncrement( &controller->ref );
        return S_OK;
    }
    if (IsEqualIID( iid, &IID_ICoreWebView2CompositionController ) ||
        IsEqualIID( iid, &IID_ICoreWebView2CompositionController2 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2CompositionController3 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2CompositionController4 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2CompositionController5 ))
    {
        *out = &controller->composition_iface;
        InterlockedIncrement( &controller->ref );
        return S_OK;
    }
    WARN( "%s not implemented\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE composition_AddRef( ICoreWebView2CompositionController5 *iface )
{
    return InterlockedIncrement( &impl_from_ICoreWebView2CompositionController4( iface )->ref );
}

static ULONG STDMETHODCALLTYPE composition_Release( ICoreWebView2CompositionController5 *iface )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    return controller_Release( &controller->ICoreWebView2Controller4_iface );
}

static HRESULT STDMETHODCALLTYPE composition_get_RootVisualTarget( ICoreWebView2CompositionController5 *iface,
        IUnknown **target )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    if (!target) return E_POINTER;
    *target = controller->root_visual;
    if (*target) IUnknown_AddRef( *target );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE composition_put_RootVisualTarget( ICoreWebView2CompositionController5 *iface,
        IUnknown *target )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    if (target) IUnknown_AddRef( target );
    if (controller->root_visual) IUnknown_Release( controller->root_visual );
    controller->root_visual = target;
    return S_OK;
}

/* user32's own, which shcore's GetDpiForMonitor calls */
WINUSERAPI BOOL WINAPI GetDpiForMonitorInternal( HMONITOR monitor, UINT type, UINT *x, UINT *y );

/* The DPI of the application's pixels, and the one Wine enlarges its windows to. They are the same if it
 * is aware of the monitor's DPI. That one can change while it runs, but a window has the old one until it
 * is placed again: two of its corners in both pixels tell which it has. FALSE if the monitor's is not known. */
BOOL controller_pixel_dpi( struct controller *controller, UINT *app, UINT *screen )
{
    DPI_AWARENESS_CONTEXT context, window = GetWindowDpiAwarenessContext( controller->parent );
    HWND root = GetAncestor( controller->parent, GA_ROOT );
    RECT own = {0}, real;
    HMONITOR monitor;
    UINT dpi = 0, x = 0, y = 0;
    BOOL wide;

    *app = *screen = controller_dpi( controller );
    if (GetAwarenessFromDpiAwarenessContext( window ) == DPI_AWARENESS_PER_MONITOR_AWARE) return TRUE;
    monitor = MonitorFromWindow( controller->parent, MONITOR_DEFAULTTONEAREST );
    context = SetThreadDpiAwarenessContext( DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 );
    if (monitor) GetDpiForMonitorInternal( monitor, 0 /* MDT_EFFECTIVE_DPI */, &dpi, &y );
    /* the smaller one, as Wine does, if the display mode has another shape than the screen */
    if (!dpi || !GetDpiForMonitorInternal( monitor, 2 /* MDT_RAW_DPI */, &x, &y ) || !x || !y) x = y = dpi;
    if (window) SetThreadDpiAwarenessContext( window );
    GetWindowRect( root, &own );
    real = own;
    if (!LogicalToPhysicalPointForPerMonitorDPI( root, (POINT *)&real.left ) ||
        !LogicalToPhysicalPointForPerMonitorDPI( root, (POINT *)&real.right )) SetRectEmpty( &real );
    if (context) SetThreadDpiAwarenessContext( context );

    OffsetRect( &own, -own.left, -own.top );
    OffsetRect( &real, -real.left, -real.top );
    if (dpi) *screen = min( x, y );
    wide = own.right > own.bottom;
    if (dpi && (wide ? real.right : real.bottom))
    {
        int size = wide ? own.right : own.bottom, start = page_dpi();
        int has = MulDiv( *app, wide ? real.right : real.bottom, size ), off = 1 + *app / size;
        /* a small window's size does not tell it exactly, but mostly it is one of these */
        if (abs( has - (int)dpi ) <= off) has = dpi;
        else if (abs( has - start ) <= off) has = start;
        *screen = MulDiv( *screen, has, dpi );
    }
    return dpi != 0;
}

/* Draws the page at the scale of the window it is in: that of the monitor if the application is aware of
 * it, otherwise by how much Wine enlarges the window, so that the page keeps its size. A scale that the
 * application set counts instead of its own DPI. The browser has the scale Wine had when it started. */
static void controller_check_scale( struct controller *controller )
{
    double monitor = (double)controller_dpi( controller ) / USER_DEFAULT_SCREEN_DPI, scale;
    struct msg_writer w;
    UINT app, screen;
    BOOL changed;
    char text[32];

    if (controller->closed) return;
    if (controller->detect_scale_changes) controller->own_scale = FALSE;
    if (!controller_pixel_dpi( controller, &app, &screen )) return;
    scale = (controller->own_scale ? controller->rasterization_scale : monitor) * screen / app;
    scale = scale * USER_DEFAULT_SCREEN_DPI / page_dpi();
    if (fabs( scale - controller->drawn_scale ) > 1e-4)
    {
        controller->drawn_scale = scale;
        TRACE( "controller %p is drawn at %f of the browser's scale\n", controller, scale );
        sprintf( text, "%.12g", scale );
        msg_start( &w, WV2_SET_SCALE, controller->view, 0 );
        msg_add_str( &w, text );
        host_send( controller->host, &w );
    }
    changed = controller->detect_scale_changes && controller->rasterization_scale != monitor;
    if (!changed) return;
    controller->rasterization_scale = monitor;
    if (controller->bounds_mode == COREWEBVIEW2_BOUNDS_MODE_USE_RASTERIZATION_SCALE) controller_place_window( controller );
    event_invoke( &controller->rasterization_scale_changed, controller_sender( controller ), NULL );
}

/* The application's pixels to those of the screen. The first one of them: the browser rounds down
 * to its units, and gets back what the application gave. */
static LONG to_screen_pixels( LONG value, UINT app, UINT screen )
{
    return (LONG)ceil( (double)value * screen / app );
}

static HRESULT STDMETHODCALLTYPE composition_SendMouseInput( ICoreWebView2CompositionController5 *iface,
        COREWEBVIEW2_MOUSE_EVENT_KIND event_kind, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS virtual_keys,
        UINT32 mouse_data, POINT point )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    UINT app_dpi, screen_dpi;
    struct msg_writer w;
    if (controller->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    controller_pixel_dpi( controller, &app_dpi, &screen_dpi );
    msg_start( &w, WV2_MOUSE_INPUT, controller->view, 0 );
    msg_add_int( &w, event_kind );
    msg_add_int( &w, virtual_keys );
    msg_add_int( &w, mouse_data );
    msg_add_int( &w, to_screen_pixels( point.x, app_dpi, screen_dpi ) );
    msg_add_int( &w, to_screen_pixels( point.y, app_dpi, screen_dpi ) );
    return host_send( controller->host, &w );
}

static HRESULT STDMETHODCALLTYPE composition_SendPointerInput( ICoreWebView2CompositionController5 *iface,
        COREWEBVIEW2_POINTER_EVENT_KIND event_kind, ICoreWebView2PointerInfo *pointer_info )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    struct msg_writer w;
    DWORD kind = 0;
    UINT32 flags = 0, frame_id = 0;
    UINT app_dpi, screen_dpi;
    POINT location = {0};

    if (!pointer_info) return E_INVALIDARG;
    ICoreWebView2PointerInfo_get_PointerKind( pointer_info, &kind );
    ICoreWebView2PointerInfo_get_PointerFlags( pointer_info, &flags );
    ICoreWebView2PointerInfo_get_FrameId( pointer_info, &frame_id );
    ICoreWebView2PointerInfo_get_PixelLocation( pointer_info, &location );
    if (controller->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    controller_pixel_dpi( controller, &app_dpi, &screen_dpi );
    msg_start( &w, WV2_POINTER_INPUT, controller->view, 0 );
    msg_add_int( &w, event_kind );
    msg_add_int( &w, kind );
    msg_add_int( &w, flags );
    msg_add_int( &w, frame_id );
    msg_add_int( &w, to_screen_pixels( location.x, app_dpi, screen_dpi ) );
    msg_add_int( &w, to_screen_pixels( location.y, app_dpi, screen_dpi ) );
    return host_send( controller->host, &w );
}

static HRESULT STDMETHODCALLTYPE composition_get_Cursor( ICoreWebView2CompositionController5 *iface, HCURSOR *cursor )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    if (!cursor) return E_POINTER;
    *cursor = controller->cursor;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE composition_get_SystemCursorId( ICoreWebView2CompositionController5 *iface,
        UINT32 *system_cursor_id )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    if (!system_cursor_id) return E_POINTER;
    *system_cursor_id = controller->system_cursor_id;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE composition_add_CursorChanged( ICoreWebView2CompositionController5 *iface,
        ICoreWebView2CursorChangedEventHandler *handler, EventRegistrationToken *token )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    return event_add( &controller->cursor_changed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE composition_remove_CursorChanged( ICoreWebView2CompositionController5 *iface,
        EventRegistrationToken token )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    return event_remove( &controller->cursor_changed, token );
}

static HRESULT STDMETHODCALLTYPE composition_get_AutomationProvider( ICoreWebView2CompositionController5 *iface,
        IUnknown **provider )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    HWND hwnd;
    if (!provider) return E_POINTER;
    *provider = NULL;
    if (controller->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    hwnd = controller->window ? controller->window : controller->parent;
    if (!IsWindow( hwnd )) return E_INVALIDARG;
    return automation_provider_create( hwnd, provider );
}

static HRESULT STDMETHODCALLTYPE composition_DragEnter( ICoreWebView2CompositionController5 *iface,
        IDataObject *data_object, DWORD key_state, POINT point, DWORD *effect )
{
    (void)iface; (void)data_object; (void)key_state; (void)point;
    if (!effect) return E_POINTER;
    if (*effect & DROPEFFECT_COPY) *effect = DROPEFFECT_COPY;
    else *effect = DROPEFFECT_NONE;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE composition_DragLeave( ICoreWebView2CompositionController5 *iface )
{
    (void)iface;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE composition_DragOver( ICoreWebView2CompositionController5 *iface,
        DWORD key_state, POINT point, DWORD *effect )
{
    (void)iface; (void)key_state; (void)point;
    if (!effect) return E_POINTER;
    if (*effect & DROPEFFECT_COPY) *effect = DROPEFFECT_COPY;
    else *effect = DROPEFFECT_NONE;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE composition_Drop( ICoreWebView2CompositionController5 *iface,
        IDataObject *data_object, DWORD key_state, POINT point, DWORD *effect )
{
    (void)iface; (void)data_object; (void)key_state; (void)point;
    if (!effect) return E_POINTER;
    if (*effect & DROPEFFECT_COPY) *effect = DROPEFFECT_COPY;
    else *effect = DROPEFFECT_NONE;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE composition_GetNonClientRegionAtPoint( ICoreWebView2CompositionController5 *iface,
        POINT point, COREWEBVIEW2_NON_CLIENT_REGION_KIND *value )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    RECT bounds = pixel_bounds( controller );
    if (!value) return E_POINTER;
    if (point.x < bounds.left || point.x >= bounds.right ||
        point.y < bounds.top || point.y >= bounds.bottom)
        *value = COREWEBVIEW2_NON_CLIENT_REGION_KIND_NOWHERE;
    else
        *value = COREWEBVIEW2_NON_CLIENT_REGION_KIND_CLIENT;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE composition_QueryNonClientRegion( ICoreWebView2CompositionController5 *iface,
        COREWEBVIEW2_NON_CLIENT_REGION_KIND kind, ICoreWebView2RegionRectCollectionView **rects )
{
    (void)iface; (void)kind;
    return region_rects_create_empty( rects );
}

static HRESULT STDMETHODCALLTYPE composition_add_NonClientRegionChanged( ICoreWebView2CompositionController5 *iface,
        ICoreWebView2NonClientRegionChangedEventHandler *handler, EventRegistrationToken *token )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    return event_add( &controller->non_client_region_changed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE composition_remove_NonClientRegionChanged( ICoreWebView2CompositionController5 *iface,
        EventRegistrationToken token )
{
    struct controller *controller = impl_from_ICoreWebView2CompositionController4( iface );
    return event_remove( &controller->non_client_region_changed, token );
}

#include "controller_composition_vtbl.h"

static void controller_copy_option_string( WCHAR **target, const WCHAR *value, const WCHAR *fallback )
{
    const WCHAR *src = value && *value ? value : fallback;
    free( *target );
    *target = wcsdup( src );
}

/* White, or WEBVIEW2_DEFAULT_BACKGROUND_COLOR (hexadecimal AARRGGBB) as with Edge */
COREWEBVIEW2_COLOR controller_default_background( void )
{
    COREWEBVIEW2_COLOR color = { 255, 255, 255, 255 };
    WCHAR buf[16], *end;
    DWORD len = GetEnvironmentVariableW( L"WEBVIEW2_DEFAULT_BACKGROUND_COLOR", buf, ARRAY_SIZE(buf) );
    ULONG value;

    if (!len || len >= ARRAY_SIZE(buf)) return color;
    value = wcstoul( buf, &end, 16 );
    if (*end) return color;
    color.A = value >> 24;
    color.R = (value >> 16) & 0xff;
    color.G = (value >> 8) & 0xff;
    color.B = value & 0xff;
    if (color.A != 0 && color.A != 255) color.A = 255;
    return color;
}

static HRESULT controller_apply_options( struct controller *controller, ICoreWebView2ControllerOptions *options )
{
    LPWSTR name = NULL, locale = NULL;
    BOOL in_private = FALSE;
    HRESULT hr = S_OK;

    controller_copy_option_string( &controller->profile_name, L"Default", L"Default" );
    controller_copy_option_string( &controller->script_locale, L"", L"" );
    if (!controller->profile_name || !controller->script_locale) return E_OUTOFMEMORY;
    if (!options) return S_OK;

    if (SUCCEEDED(ICoreWebView2ControllerOptions_get_ProfileName( options, &name )))
    {
        controller_copy_option_string( &controller->profile_name, name, L"Default" );
        if (!controller->profile_name) { hr = E_OUTOFMEMORY; goto done; }
    }
    if (FAILED(ICoreWebView2ControllerOptions_get_IsInPrivateModeEnabled( options, &in_private ))) in_private = FALSE;
    controller->in_private = !!in_private;
    {
        ICoreWebView2ControllerOptions2 *options2 = NULL;
        if (SUCCEEDED(IUnknown_QueryInterface( (IUnknown *)options, &IID_ICoreWebView2ControllerOptions2,
                                                (void **)&options2 )) && options2)
        {
            if (SUCCEEDED(ICoreWebView2ControllerOptions2_get_ScriptLocale( options2, &locale )))
            {
                controller_copy_option_string( &controller->script_locale, locale, L"" );
                if (!controller->script_locale) hr = E_OUTOFMEMORY;
            }
            ICoreWebView2ControllerOptions2_Release( options2 );
        }
    }
    {
        ICoreWebView2ControllerOptions3 *options3 = NULL;
        ICoreWebView2ControllerOptions4 *options4 = NULL;
        COREWEBVIEW2_COLOR color;
        BOOL allow;

        if (SUCCEEDED(IUnknown_QueryInterface( (IUnknown *)options, &IID_ICoreWebView2ControllerOptions3,
                                                (void **)&options3 )) && options3)
        {
            if (SUCCEEDED(ICoreWebView2ControllerOptions3_get_DefaultBackgroundColor( options3, &color )))
                controller->background = color;
            ICoreWebView2ControllerOptions3_Release( options3 );
        }
        if (SUCCEEDED(IUnknown_QueryInterface( (IUnknown *)options, &IID_ICoreWebView2ControllerOptions4,
                                                (void **)&options4 )) && options4)
        {
            if (SUCCEEDED(ICoreWebView2ControllerOptions4_get_AllowHostInputProcessing( options4, &allow )))
                controller->allow_host_input_processing = !!allow;
            ICoreWebView2ControllerOptions4_Release( options4 );
        }
    }
done:
    if (name) CoTaskMemFree( name );
    if (locale) CoTaskMemFree( locale );
    return hr;
}

static HRESULT controller_create_internal( struct environment *env, HWND parent, BOOL composition,
        ICoreWebView2ControllerOptions *options,
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *handler,
        ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *comp_handler )
{
    ICoreWebView2Environment *env_iface = environment_iface( env );
    struct controller *controller;
    struct msg_writer w;
    UINT_PTR xid;
    RECT rect;
    HRESULT hr;

    if (!(controller = calloc( 1, sizeof(*controller) ))) return E_OUTOFMEMORY;
    controller->ICoreWebView2Controller4_iface.lpVtbl = &controller_vtbl;
    controller->composition_iface.lpVtbl = &composition_vtbl;
    controller->thread = GetCurrentThreadId();
    controller->ref = 1;    /* ours, held until the browser is created: the completed handler
                               takes its own reference if it keeps the controller */
    controller->background = controller_default_background();
    if (FAILED(hr = controller_apply_options( controller, options )))
    {
        free( controller );
        return hr;
    }
    controller->env = env_iface;
    ICoreWebView2Environment_AddRef( env_iface );
    controller->host = environment_host( env_iface );
    host_add_ref( controller->host );
    controller->parent = parent;
    controller->visible = TRUE;
    controller->is_composition = composition;
    controller->zoom = 1.0;
    controller->rasterization_scale = (double)controller_dpi( controller ) / USER_DEFAULT_SCREEN_DPI;
    controller->detect_scale_changes = TRUE;
    controller->drawn_scale = 1.0;
    controller->allow_external_drop = TRUE;
    controller->cursor = LoadCursorW( NULL, (const WCHAR *)IDC_ARROW );
    controller->system_cursor_id = 32512;   /* IDC_ARROW */
    event_list_init( &controller->zoom_factor_changed );
    event_list_init( &controller->move_focus_requested );
    event_list_init( &controller->got_focus );
    event_list_init( &controller->lost_focus );
    event_list_init( &controller->accelerator_key_pressed );
    event_list_init( &controller->rasterization_scale_changed );
    event_list_init( &controller->cursor_changed );
    event_list_init( &controller->non_client_region_changed );

    GetClientRect( parent, &rect );
    controller->bounds = rect;
    if (!(controller->message_window = message_window_create( controller_message, controller, &controller->ref )))
    {
        hr = E_FAIL;
        goto failed;
    }
    /* winex11 gives it an X window of its own, the browser's parent */
    if (!(xid = prepare_browser_xwindow( controller, &rect )))
    {
        ERR( "no X window for the browser; only the X11 driver is supported\n" );
        hr = E_FAIL;
        goto failed;
    }

    controller->view = host_new_view( controller->host );
    host_register_view( controller->host, controller->view, controller->message_window );
    if (composition)
    {
        controller->composition_created_handler = comp_handler;
        ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler_AddRef( comp_handler );
    }
    else
    {
        controller->created_handler = handler;
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler_AddRef( handler );
    }

    msg_start( &w, WV2_CREATE, controller->view, 0 );
    {
        char buf[32];
        sprintf( buf, "%#Ix", xid );
        msg_add_str( &w, buf );
    }
    msg_add_int( &w, rect.right - rect.left );
    msg_add_int( &w, rect.bottom - rect.top );
    msg_add_int( &w, ((UINT)controller->background.A << 24) | ((UINT)controller->background.R << 16) |
                     ((UINT)controller->background.G << 8) | controller->background.B );
    msg_add_int( &w, 1 );   /* context menus */
    msg_add_int( &w, 1 );   /* accelerator keys */
    msg_add_int( &w, 1 );   /* script dialogs */
    msg_add_wstr( &w, controller->profile_name );
    msg_add_int( &w, controller->in_private );
    msg_add_wstr( &w, controller->script_locale );
    hr = host_send( controller->host, &w );
    if (FAILED(hr))
    {
        /* the browser can't be reached, mostly as it is gone, maybe before it reported in: the
         * environment was handed over without waiting for it, so the application learns it
         * here, as from WebView2 */
        WARN( "can't send to the browser process (%#lx); controller %p fails\n", hr, controller );
        post_loader_message( controller->message_window, WV2_PROCESS_FAILED, controller->view );
        return S_OK;
    }
    TRACE( "controller %p, view %u, parent %p, window %p, X window %#Ix%s\n", controller, controller->view, parent,
           controller->window, xid, composition ? " (composition)" : "" );
    return S_OK;

failed:
    if (controller->window) DestroyWindow( controller->window );
    controller->window = NULL;
    controller->ref = 1;
    controller->closed = TRUE;
    ICoreWebView2Controller4_Release( &controller->ICoreWebView2Controller4_iface );
    return hr;
}

HRESULT controller_create( struct environment *env, HWND parent, ICoreWebView2ControllerOptions *options,
                           ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *handler )
{
    return controller_create_internal( env, parent, FALSE, options, handler, NULL );
}

HRESULT controller_create_composition( struct environment *env, HWND parent, ICoreWebView2ControllerOptions *options,
        ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *handler )
{
    return controller_create_internal( env, parent, TRUE, options, NULL, handler );
}
