/*
 * CoreWebView2: navigation, scripts, host objects, web resources, and its settings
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
#include <shellapi.h>
#include <shlwapi.h>
#include "shlobj.h"
#include "args.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

struct script_request
{
    struct list entry;
    UINT req;
    UINT32 frame_id;     /* 0 for the main frame */
    IUnknown *handler;   /* ExecuteScript(WithResult) or AddScriptToExecuteOnDocumentCreated completion */
    BOOL execute;
    BOOL with_result;
};

struct cdp_request
{
    struct list entry;
    UINT req;
    IUnknown *handler;
};

struct capture_request
{
    struct list entry;
    UINT req;
    IStream *stream;
    IUnknown *handler;
};

struct content_request    /* GetContent */
{
    struct list entry;
    UINT req;
    IUnknown *handler;
};

struct print_request
{
    struct list entry;
    UINT req;
    int kind;   /* 0 PrintToPdf, 1 PrintToPdfStream, 2 Print */
    IUnknown *handler;
};

struct favicon_request
{
    struct list entry;
    UINT req;
    IUnknown *handler;
};

struct devtools_receiver
{
    ICoreWebView2DevToolsProtocolEventReceiver iface;
    LONG ref;
    struct webview *webview;
    WCHAR *event_name;
    struct event_list handlers;
    struct list entry;
};

struct host_object
{
    struct list entry;
    WCHAR *name;
    VARIANT object;
    LONG handed_out;    /* for an object returned to script ("@"): times its name was sent */
};

struct resource_filter
{
    struct list entry;
    WCHAR *uri;
    COREWEBVIEW2_WEB_RESOURCE_CONTEXT context;
    COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS kinds;
};

/* Two interfaces that the .NET library of the WebView2 SDK declares: with them it gives the WebView an object
 * that knows the methods of .NET objects, whose IDispatch does not tell them from properties. */
static const GUID IID_ICoreWebView2PrivatePartial =
    { 0x2c94dd56, 0xe252, 0x40a1, { 0xba, 0x7e, 0xb1, 0x94, 0x17, 0xb2, 0x6a, 0x60 } };
static const GUID IID_ICoreWebView2PrivateHostObjectHelper =
    { 0x1656d586, 0xe714, 0x4092, { 0x9c, 0x76, 0x01, 0x46, 0x47, 0x94, 0x0e, 0xff } };

struct host_object_helper;

struct host_object_helper_vtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)( struct host_object_helper *iface, REFIID iid, void **out );
    ULONG (STDMETHODCALLTYPE *AddRef)( struct host_object_helper *iface );
    ULONG (STDMETHODCALLTYPE *Release)( struct host_object_helper *iface );
    HRESULT (STDMETHODCALLTYPE *IsMethodMember)( struct host_object_helper *iface, VARIANT *object, LPCWSTR member,
                                                 BOOL *is_method );
};

struct host_object_helper
{
    const struct host_object_helper_vtbl *lpVtbl;
};

/* The second one also knows the methods that go on after they return, those with a Task */
static const GUID IID_ICoreWebView2PrivateHostObjectHelper2 =
    { 0xa791a659, 0x3ad9, 0x41c3, { 0x9c, 0x7e, 0x76, 0x8f, 0xcc, 0x23, 0x36, 0x66 } };
static const GUID IID_ICoreWebView2PrivateHostObjectAsyncMethodContinuation =
    { 0xff1bbf9a, 0x37e0, 0x45f8, { 0x88, 0xc5, 0x9d, 0xf6, 0xb5, 0xdd, 0x5f, 0x4c } };

struct method_continuation;

struct host_object_helper2
{
    const struct host_object_helper2_vtbl *lpVtbl;
};

struct host_object_helper2_vtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)( struct host_object_helper2 *iface, REFIID iid, void **out );
    ULONG (STDMETHODCALLTYPE *AddRef)( struct host_object_helper2 *iface );
    ULONG (STDMETHODCALLTYPE *Release)( struct host_object_helper2 *iface );
    HRESULT (STDMETHODCALLTYPE *IsAsyncMethod)( struct host_object_helper2 *iface, VARIANT *object, LPCWSTR member,
                                                INT count, BOOL *is_async );
    HRESULT (STDMETHODCALLTYPE *SetAsyncMethodContinuation)( struct host_object_helper2 *iface, VARIANT *object,
                                                             LPCWSTR member, INT count, VARIANT *result,
                                                             struct method_continuation *continuation );
};

struct method_continuation_vtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)( struct method_continuation *iface, REFIID iid, void **out );
    ULONG (STDMETHODCALLTYPE *AddRef)( struct method_continuation *iface );
    ULONG (STDMETHODCALLTYPE *Release)( struct method_continuation *iface );
    HRESULT (STDMETHODCALLTYPE *Invoke)( struct method_continuation *iface, HRESULT error, VARIANT *result );
};

struct method_continuation
{
    const struct method_continuation_vtbl *lpVtbl;
};

/* Called once the method has ended, on any thread. It knows the WebView by its message window only, and the
 * WebView has a reference in its list of running methods. */
struct running_method
{
    struct method_continuation iface;
    LONG ref;
    struct list entry;
    IUnknown *marshaler;
    HWND window;
    UINT view, req;
    LONG called, ended;
    HRESULT hr;
    VARIANT result;
};

struct webview_partial
{
    const struct webview_partial_vtbl *lpVtbl;
};

struct webview_partial_vtbl
{
    HRESULT (STDMETHODCALLTYPE *QueryInterface)( struct webview_partial *iface, REFIID iid, void **out );
    ULONG (STDMETHODCALLTYPE *AddRef)( struct webview_partial *iface );
    ULONG (STDMETHODCALLTYPE *Release)( struct webview_partial *iface );
    HRESULT (STDMETHODCALLTYPE *AddHostObjectHelper)( struct webview_partial *iface, IUnknown *helper );
};

struct webview
{
    ICoreWebView2_29 ICoreWebView2_19_iface;
    struct webview_partial partial_iface;
    struct host_object_helper *helpers[4];
    struct list running_methods;
    LONG ref;
    DWORD thread;       /* the thread it is used on: its controller's */
    struct controller *controller;  /* NULL once the controller is gone */
    WCHAR *profile_name;            /* the controller's profile options, for get_Profile */
    BOOL in_private;
    ICoreWebView2Environment *env;
    struct host *host;
    UINT view;
    BOOL closed;
    ICoreWebView2Settings *settings;
    struct find *find;          /* ICoreWebView2_28::Find, created on first use */
    WCHAR *source;
    WCHAR *title;
    BOOL can_go_back, can_go_forward;
    BOOL opened_by_page;   /* given with put_NewWindow */
    UINT64 navigation_id;
    struct list script_requests;
    struct list frames;
    struct list downloads;
    struct list download_files;
    struct list cdp_requests;
    struct list capture_requests;
    struct list content_requests;
    struct list print_requests;
    struct list favicon_requests;
    struct list devtools_receivers;
    struct list host_objects;
    struct list resource_filters;
    struct event_list navigation_starting;
    struct event_list content_loading;
    struct event_list source_changed;
    struct event_list history_changed;
    struct event_list navigation_completed;
    struct event_list dom_content_loaded;
    struct event_list web_message_received;
    struct event_list new_window_requested;
    struct event_list document_title_changed;
    struct event_list web_resource_requested;
    struct event_list process_failed;
    struct event_list frame_navigation_starting;
    struct event_list frame_navigation_completed;
    struct event_list script_dialog_opening;
    struct event_list permission_requested;
    struct event_list frame_created;
    struct event_list download_starting;
    struct event_list client_certificate_requested;
    struct event_list contains_fullscreen_element_changed;
    struct event_list window_close_requested;
    struct event_list web_resource_response_received;
    struct event_list is_muted_changed;
    struct event_list is_document_playing_audio_changed;
    struct event_list is_default_download_dialog_open_changed;
    struct event_list basic_authentication_requested;
    struct event_list context_menu_requested;
    struct event_list status_bar_text_changed;
    struct event_list server_certificate_error_detected;
    struct event_list favicon_changed;
    struct event_list save_as_ui_showing;
    struct event_list save_file_security_check_starting;
    struct save_as *save_as;
    struct event_list notification_received;
    struct event_list screen_capture_starting;
    struct event_list dedicated_worker_created;
    struct list workers;
    struct notifications *notifications;
    struct event_list launching_external_uri_scheme;
    BOOL is_suspended, is_muted, playing_audio, download_dialog_open;
    BOOL hidden;    /* the controller's IsVisible is FALSE */
    COREWEBVIEW2_DEFAULT_DOWNLOAD_DIALOG_CORNER_ALIGNMENT dialog_corner;
    POINT dialog_margin;
    COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL memory_level;
    WCHAR *status_bar_text;
    WCHAR *favicon_uri;
    ICoreWebView2Profile *profile;
    ICoreWebView2CookieManager *cookie_manager;
    ICoreWebView2ContextMenuItem **last_menu_items;
    UINT last_menu_item_count;
};

static inline struct webview *impl_from_ICoreWebView2_19( ICoreWebView2_29 *iface )
{
    return CONTAINING_RECORD( iface, struct webview, ICoreWebView2_19_iface );
}

ICoreWebView2 *webview_iface( struct webview *webview )
{
    return (ICoreWebView2 *)&webview->ICoreWebView2_19_iface;
}

static IUnknown *webview_sender( struct webview *webview )
{
    return (IUnknown *)&webview->ICoreWebView2_19_iface;
}

static HRESULT send_simple( struct webview *webview, UINT type )
{
    struct msg_writer w;
    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    msg_start( &w, type, webview->view, 0 );
    return host_send( webview->host, &w );
}

static HRESULT send_string( struct webview *webview, UINT type, UINT req, const WCHAR *str )
{
    struct msg_writer w;
    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    msg_start( &w, type, webview->view, req );
    msg_add_wstr( &w, str );
    return host_send( webview->host, &w );
}

/* a WebView the application gave for a window a page opens: the page chose the address */
HRESULT webview_navigate_opened( ICoreWebView2 *iface, const WCHAR *uri )
{
    struct webview *webview = impl_from_ICoreWebView2_19( (ICoreWebView2_29 *)iface );
    struct msg_writer w;

    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    msg_start( &w, WV2_NAVIGATE, webview->view, 0 );
    msg_add_wstr( &w, uri );
    msg_add_int( &w, 1 );
    webview->opened_by_page = TRUE;
    return host_send( webview->host, &w );
}

/* The path of a file as an address; prefix is what comes before it */
static WCHAR *file_uri( const WCHAR *prefix, const WCHAR *path, size_t len )
{
    WCHAR *ret, *p;
    size_t i;

    if (!(ret = malloc( (wcslen( prefix ) + len * 3 + 2) * sizeof(WCHAR) ))) return NULL;
    wcscpy( ret, prefix );
    p = ret + wcslen( ret );
    for (i = 0; i < len; i++)
    {
        if (path[i] == '\\') *p++ = '/';
        else if (path[i] == '#' || path[i] == '?' || path[i] == '%')
        {
            swprintf( p, 4, L"%%%02X", path[i] );
            p += 3;
        }
        else *p++ = path[i];
    }
    *p = 0;
    return ret;
}

static BOOL is_slash( WCHAR c )
{
    return c == '/' || c == '\\';
}

static BOOL is_letter( WCHAR c )
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/* A host and a port there can be: what else is wrong with them the browser says */
static BOOL valid_authority( const WCHAR *str, const WCHAR *end )
{
    const WCHAR *p, *host, *port = NULL;
    unsigned int number = 0;

    while (str < end && is_slash( *str )) str++;
    for (p = str; p < end && !is_slash( *p ) && *p != '?' && *p != '#'; p++) ;
    end = p;
    for (host = str, p = str; p < end; p++) if (*p == '@') host = p + 1;
    if (host < end && *host == '[')
    {
        for (p = host + 1; p < end && *p != ']'; p++)
            if (!(*p >= '0' && *p <= '9') && !(*p >= 'a' && *p <= 'f') && !(*p >= 'A' && *p <= 'F')
                    && *p != ':' && *p != '.') return FALSE;
        if (p == end || p == host + 1) return FALSE;
        if (++p < end && *p != ':') return FALSE;
        if (p < end) port = p + 1;
    }
    else
    {
        for (p = host; p < end && *p != ':'; p++) ;
        if (p == host) return FALSE;
        if (p < end) port = p + 1;
    }
    for (p = port; p && p < end; p++)
    {
        if (*p < '0' || *p > '9') return FALSE;
        if ((number = number * 10 + *p - '0') > 65535) return FALSE;
    }
    return TRUE;
}

/* What Navigate goes to: an absolute address or the path of a file; NULL if it is neither */
static WCHAR *navigate_uri( const WCHAR *str )
{
    static const WCHAR * const with_host[] = { L"http", L"https", L"ws", L"wss", L"ftp" };
    const WCHAR *end, *colon;
    WCHAR drive[12] = L"file:///C:", *ret;
    size_t i;

    while (*str && *str <= ' ') str++;
    for (end = str + wcslen( str ); end > str && end[-1] <= ' '; end--) ;
    if (is_letter( *str ) && str[1] == ':')
    {
        drive[8] = *str >= 'a' ? *str - 'a' + 'A' : *str;
        if (end - str > 2 && !is_slash( str[2] )) wcscat( drive, L"/" );
        return file_uri( drive, str + 2, end - str - 2 );
    }
    if (is_slash( *str ) && is_slash( str[1] )) return file_uri( L"file:", str, end - str );
    if (!is_letter( *str )) return NULL;
    for (colon = str; colon < end && *colon != ':'; colon++)
        if (!is_letter( *colon ) && !(*colon >= '0' && *colon <= '9') && *colon != '+' && *colon != '-'
                && *colon != '.') return NULL;
    if (colon == end) return NULL;
    for (i = 0; i < ARRAY_SIZE(with_host); i++)
        if (wcslen( with_host[i] ) == colon - str && !_wcsnicmp( with_host[i], str, colon - str )
                && !valid_authority( colon + 1, end )) return NULL;
    if ((ret = malloc( (end - str + 1) * sizeof(WCHAR) )))
    {
        memcpy( ret, str, (end - str) * sizeof(WCHAR) );
        ret[end - str] = 0;
    }
    return ret;
}

static void send_host_objects( struct webview *webview )
{
    struct host_object *object;
    struct msg_writer w;

    msg_start( &w, WV2_SET_HOST_OBJECTS, webview->view, 0 );
    LIST_FOR_EACH_ENTRY( object, &webview->host_objects, struct host_object, entry )
        if (object->name[0] != '@') msg_add_wstr( &w, object->name );
    host_send( webview->host, &w );
}

HRESULT webview_register_host_object( struct webview *webview, IDispatch *object, WCHAR **name )
{
    static LONG next_id;
    struct host_object *entry;
    WCHAR buf[64];

    if (!webview || !object || !name) return E_POINTER;
    *name = NULL;
    /* the same object returned again keeps its name, so the list doesn't grow with each call */
    LIST_FOR_EACH_ENTRY( entry, &webview->host_objects, struct host_object, entry )
    {
        if (entry->name[0] == '@' && V_VT( &entry->object ) == VT_DISPATCH && V_DISPATCH( &entry->object ) == object)
        {
            if (!(*name = wcsdup( entry->name ))) return E_OUTOFMEMORY;
            entry->handed_out++;
            return S_OK;
        }
    }
    /* a name script cannot guess, so that it reaches only what it was given */
    {
        GUID guid;
        if (FAILED(CoCreateGuid( &guid ))) memset( &guid, 0, sizeof(guid) );
        swprintf( buf, ARRAY_SIZE(buf), L"@%08lx%04x%04x%02x%02x%02x%02x%02x%02x%02x%02x%lx",
                  guid.Data1, guid.Data2, guid.Data3, guid.Data4[0], guid.Data4[1], guid.Data4[2],
                  guid.Data4[3], guid.Data4[4], guid.Data4[5], guid.Data4[6], guid.Data4[7],
                  InterlockedIncrement( &next_id ) );
    }
    if (!(entry = calloc( 1, sizeof(*entry) ))) return E_OUTOFMEMORY;
    entry->name = wcsdup( buf );
    if (!entry->name) { free( entry ); return E_OUTOFMEMORY; }
    VariantInit( &entry->object );
    V_VT( &entry->object ) = VT_DISPATCH;
    V_DISPATCH( &entry->object ) = object;
    IDispatch_AddRef( object );
    entry->handed_out = 1;
    list_add_tail( &webview->host_objects, &entry->entry );
    if (!(*name = wcsdup( buf ))) return E_OUTOFMEMORY;
    return S_OK;
}

static void host_object_free( struct host_object *object )
{
    list_remove( &object->entry );
    VariantClear( &object->object );
    free( object->name );
    free( object );
}

/* The page let go of the proxies of an object returned to it (name NULL: a new top-level
 * document, which has none of them): the object is released once the page holds none of the
 * names sent. A name sent meanwhile keeps it. */
static void release_returned_objects( struct webview *webview, const WCHAR *name, LONG count )
{
    struct host_object *object, *next;

    LIST_FOR_EACH_ENTRY_SAFE( object, next, &webview->host_objects, struct host_object, entry )
    {
        if (object->name[0] != '@' || (name && wcscmp( object->name, name ))) continue;
        if (name && (object->handed_out -= count) > 0) continue;
        TRACE( "releasing %s\n", debugstr_w( object->name ) );
        host_object_free( object );
    }
}

void webview_connection( struct webview *webview, struct host **host, UINT *view )
{
    host_add_ref( webview->host );
    *host = webview->host;
    *view = webview->view;
}

/* a host object by the name the page knows it by, for one passed back as an argument */
IDispatch *webview_find_host_object( struct webview *webview, const WCHAR *name )
{
    struct host_object *entry, *found = NULL;

    if (!webview || !name) return NULL;
    LIST_FOR_EACH_ENTRY( entry, &webview->host_objects, struct host_object, entry )
        if (!wcscmp( entry->name, name )) found = entry;
    if (!found || V_VT( &found->object ) != VT_DISPATCH || !V_DISPATCH( &found->object )) return NULL;
    IDispatch_AddRef( V_DISPATCH( &found->object ) );
    return V_DISPATCH( &found->object );
}

static void webview_send_event_flags( struct webview *webview );

void webview_settings_changed( struct webview *webview )
{
    struct msg_writer w;

    webview_send_event_flags( webview );
    msg_start( &w, WV2_SET_SETTINGS, webview->view, 0 );
    msg_add_int( &w, settings_context_menus( webview->settings ) );
    msg_add_int( &w, settings_accelerator_keys( webview->settings ) );
    msg_add_int( &w, settings_flag( webview->settings, SETTING_SCRIPT ) );
    msg_add_int( &w, settings_web_messages( webview->settings ) );
    msg_add_int( &w, settings_flag( webview->settings, SETTING_HOST_OBJECTS ) );
    msg_add_int( &w, settings_flag( webview->settings, SETTING_DEV_TOOLS ) );
    msg_add_int( &w, settings_flag( webview->settings, SETTING_ZOOM_CONTROL ) );
    msg_add_int( &w, settings_flag( webview->settings, SETTING_ERROR_PAGE ) );
    msg_add_int( &w, settings_flag( webview->settings, SETTING_PINCH_ZOOM ) );
    msg_add_int( &w, settings_flag( webview->settings, SETTING_STATUS_BAR ) );
    host_send( webview->host, &w );
}

/* Messages from the host */

static void reply_int( struct webview *webview, const struct msg *msg, INT64 value )
{
    struct msg_writer w;
    msg_start( &w, WV2_REPLY, msg->view, msg->req );
    msg_add_int( &w, value );
    host_send( webview->host, &w );
}

/* the NavigationId a host message carries in field i, or the latest one */
static UINT64 msg_navigation_id( struct webview *webview, const struct msg *msg, UINT i )
{
    INT64 id = msg->count > i ? msg_int( msg, i ) : 0;
    return id > 0 ? id : webview->navigation_id;
}

static void navigation_starting( struct webview *webview, const struct msg *msg )
{
    ICoreWebView2NavigationStartingEventArgs *args;
    WCHAR *uri = msg_wstr( msg, 0 );
    BOOL cancel = FALSE;

    /* the host numbers navigations (a redirect keeps its id); older hosts do not */
    if (msg->count > 4) webview->navigation_id = msg_int( msg, 4 );
    else webview->navigation_id++;
    if (uri && (args = navigation_starting_args_create( uri, msg_int( msg, 1 ), msg_int( msg, 2 ),
            webview->navigation_id,
            msg->count > 3 ? (COREWEBVIEW2_NAVIGATION_KIND)msg_int( msg, 3 )
                           : COREWEBVIEW2_NAVIGATION_KIND_NEW_DOCUMENT )))
    {
        messages_hold();
        event_invoke( &webview->navigation_starting, webview_sender( webview ), (IUnknown *)args );
        messages_unhold();
        cancel = navigation_starting_args_cancel( args );
        ICoreWebView2NavigationStartingEventArgs_Release( args );
    }
    free( uri );
    reply_int( webview, msg, cancel );
}

struct pending_reply
{
    struct webview *webview;
    UINT view, req;
};

struct pending_download
{
    struct pending_reply reply;
    INT64 id;
    BOOL dialog;             /* the user is asked for the file */
    WCHAR *suggested;
    WCHAR *default_path;     /* what the application was told; NULL: there is none */
};

static void new_window_done( void *context, BOOL handled )
{
    struct pending_reply *pending = context;
    struct msg_writer w;

    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    msg_add_int( &w, handled );
    host_send( pending->webview->host, &w );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( pending );
}

static void new_window_requested( struct webview *webview, const struct msg *msg )
{
    ICoreWebView2NewWindowRequestedEventArgs *args;
    struct pending_reply *pending;
    WCHAR *uri, *name = NULL, *frame_name = NULL, *frame_source = NULL;
    BOOL has_position = FALSE, has_size = FALSE;
    UINT32 left = 0, top = 0, width = 0, height = 0;
    BOOL menu_bar = TRUE, status_bar = TRUE, toolbar = TRUE, scrollbars = TRUE;

    if (!event_has_handlers( &webview->new_window_requested ) || !(pending = malloc( sizeof(*pending) )))
    {
        reply_int( webview, msg, 0 );
        return;
    }
    pending->webview = webview;
    pending->view = msg->view;
    pending->req = msg->req;
    ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
    uri = msg_wstr( msg, 0 );
    if (msg->count > 2) name = msg_wstr( msg, 2 );
    if (msg->count > 3) frame_name = msg_wstr( msg, 3 );
    if (msg->count > 4) frame_source = msg_wstr( msg, 4 );
    if (msg->count > 5) has_position = !!msg_int( msg, 5 );
    if (msg->count > 6) left = (UINT32)msg_int( msg, 6 );
    if (msg->count > 7) top = (UINT32)msg_int( msg, 7 );
    if (msg->count > 8) has_size = !!msg_int( msg, 8 );
    if (msg->count > 9) width = (UINT32)msg_int( msg, 9 );
    if (msg->count > 10) height = (UINT32)msg_int( msg, 10 );
    if (msg->count > 11) menu_bar = !!msg_int( msg, 11 );
    if (msg->count > 12) status_bar = !!msg_int( msg, 12 );
    if (msg->count > 13) toolbar = !!msg_int( msg, 13 );
    if (msg->count > 14) scrollbars = !!msg_int( msg, 14 );
    if (!uri || !(args = new_window_args_create( uri, msg_int( msg, 1 ), name, frame_name,
            frame_source, has_position, left, top, has_size, width, height,
            menu_bar, status_bar, toolbar, scrollbars, new_window_done, pending )))
    {
        free( uri ); free( name ); free( frame_name ); free( frame_source );
        new_window_done( pending, FALSE );
        return;
    }
    free( uri ); free( name ); free( frame_name ); free( frame_source );
    event_invoke( &webview->new_window_requested, webview_sender( webview ), (IUnknown *)args );
    new_window_args_complete( args );   /* replies now, or once the deferrals complete */
    ICoreWebView2NewWindowRequestedEventArgs_Release( args );
}

/* a request's body: field i is 1 and the next one the body, or field i is 0 and there is none */
static IStream *msg_stream( const struct msg *msg, UINT i )
{
    IStream *stream = NULL;
    if (msg->count > i + 1 && msg_int( msg, i )) stream_from_bytes( msg->fields[i + 1], msg->lengths[i + 1], &stream );
    return stream;
}

/* With a response, the host serves it; without one, the request goes to the network as the
 * application left it: its address, method, headers and body. */
static void web_resource_done( void *context, ICoreWebView2WebResourceResponse *response,
                               ICoreWebView2WebResourceRequest *request )
{
    struct pending_reply *pending = context;
    WCHAR *uri = NULL, *method = NULL, *headers = NULL;
    struct msg_writer w;

    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    if (response)
    {
        msg_add_int( &w, 1 );
        web_resource_response_write( response, &w );
    }
    else
    {
        msg_add_int( &w, 0 );
        if (request && SUCCEEDED(web_resource_request_get_details( request, &uri, &method, &headers, NULL )) &&
            uri && method && headers)
        {
            msg_add_wstr( &w, uri );
            msg_add_wstr( &w, method );
            msg_add_wstr( &w, headers );
            web_resource_request_write_content( request, &w );
        }
        free( uri );
        free( method );
        free( headers );
    }
    host_send( pending->webview->host, &w );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( pending );
}

static void web_resource_requested( struct webview *webview, const struct msg *msg )
{
    ICoreWebView2WebResourceRequestedEventArgs *args;
    WCHAR *uri = msg_wstr( msg, 0 ), *method = msg_wstr( msg, 1 ), *headers = msg_wstr( msg, 2 );
    struct pending_reply *pending = NULL;
    IStream *content = msg_stream( msg, 4 );

    TRACE( "%s %s\n", debugstr_w( method ), debugstr_w( uri ) );
    if (uri && method && headers && event_has_handlers( &webview->web_resource_requested ) &&
        (pending = malloc( sizeof(*pending) )))
    {
        pending->webview = webview;
        pending->view = msg->view;
        pending->req = msg->req;
        ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
        if ((args = web_resource_args_create( uri, method, headers, content,
                msg->count > 3 ? (int)msg_int( msg, 3 ) : COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
                web_resource_done, pending )))
        {
            event_invoke( &webview->web_resource_requested, webview_sender( webview ), (IUnknown *)args );
            web_resource_args_complete( args );
            ICoreWebView2WebResourceRequestedEventArgs_Release( args );
        }
        else web_resource_done( pending, NULL, NULL );
    }
    else reply_int( webview, msg, 0 );
    if (content) IStream_Release( content );
    free( uri );
    free( method );
    free( headers );
}

/* As WebView2 has it: the WebView's host objects are for its top-level document, a frame's
 * for the frame's documents whose origin it lists. Objects returned to script, "@" and a
 * name script cannot guess, are for any of them. */
static void running_method_answer( struct webview *webview, struct running_method *method, BOOL ok, char *text )
{
    struct msg_writer w;

    msg_start( &w, WV2_HOST_OBJECT_RESULT, method->view, method->req );
    msg_add_int( &w, ok );
    msg_add_str( &w, text ? text : ok ? "null" : "error" );
    host_send( webview->host, &w );
    free( text );
}

static void methods_ended( struct webview *webview )
{
    struct running_method *method;
    BOOL found;

    do
    {
        found = FALSE;
        LIST_FOR_EACH_ENTRY( method, &webview->running_methods, struct running_method, entry )
        {
            if (!InterlockedCompareExchange( &method->ended, 0, 0 ))
            {
                /* let go of without a call: the .NET library fails so for some tasks */
                if (InterlockedCompareExchange( &method->ref, 0, 0 ) > 1 ||
                    InterlockedCompareExchange( &method->ended, 0, 0 )) continue;
                method->hr = E_ABORT;
            }
            found = TRUE;
            list_remove( &method->entry );
            TRACE( "%p request %u -> %#lx\n", method, method->req, method->hr );
            if (SUCCEEDED(method->hr))
                running_method_answer( webview, method, TRUE, host_object_value( &method->result, webview ) );
            else
                running_method_answer( webview, method, FALSE, host_object_error( method->hr,
                                       V_VT( &method->result ) == VT_BSTR ? V_BSTR( &method->result ) : NULL ) );
            VariantClear( &method->result );   /* here, not on the thread that lets go of it last */
            method->called = TRUE;
            method->iface.lpVtbl->Release( &method->iface );
            break;   /* the application may have changed the list */
        }
    } while (found);
}

/* Nobody waits for them any more */
static void webview_drop_methods( struct webview *webview )
{
    struct running_method *method;

    while (!list_empty( &webview->running_methods ))
    {
        method = LIST_ENTRY( list_head( &webview->running_methods ), struct running_method, entry );
        list_remove( &method->entry );
        running_method_answer( webview, method, FALSE, strdup( "the WebView is closed" ) );
        InterlockedExchange( &method->called, TRUE );
        method->iface.lpVtbl->Release( &method->iface );
    }
}

static void host_object_called( struct webview *webview, const struct msg *msg )
{
    char *name = msg_str( msg, 0 ), *member = msg_str( msg, 1 ), *args = msg_str( msg, 2 ), *result = NULL;
    char *error = NULL;
    UINT32 frame_id = msg->count > 3 ? (UINT32)msg_int( msg, 3 ) : 0;
    WCHAR *origin = msg->count > 4 ? msg_wstr( msg, 4 ) : NULL;
    struct host_object *object;
    IDispatch *found = NULL;
    struct msg_writer w;
    WCHAR *wname;
    UINT functions = 0;
    HRESULT hr = E_FAIL;

    /* "\1r": the page let go of an object returned to it, [the times it received it] */
    if (name && member && !strcmp( member, "\1r" ) && (wname = utf8_to_wstr( name, -1 )))
    {
        LONG count = args && args[0] == '[' ? strtol( args + 1, NULL, 10 ) : 0;
        if (wname[0] == '@' && count > 0) release_returned_objects( webview, wname, count );
        free( wname );
        hr = S_OK;
        result = strdup( "null" );
        goto done;
    }
    if (name && (wname = utf8_to_wstr( name, -1 )))
    {
        if (!frame_id || wname[0] == '@')
        {
            LIST_FOR_EACH_ENTRY( object, &webview->host_objects, struct host_object, entry )
                if (!wcscmp( object->name, wname ) && V_VT( &object->object ) == VT_DISPATCH)
                    found = V_DISPATCH( &object->object );
            if (found) IDispatch_AddRef( found );
        }
        else found = frame_obj_host_object( &webview->frames, frame_id, wname, origin );
        free( wname );
    }
    if (!settings_flag( webview->settings, SETTING_HOST_OBJECTS ))
        error = strdup( "host objects are not allowed" );
    else if (found)
        hr = host_object_call( found, member, args, webview, frame_id, msg_int( msg, 5 ) ? 0 : msg->req, &functions,
                               &result, &error );
    else error = strdup( "no such host object" );
    if (found) IDispatch_Release( found );
    /* the page's functions the call did not take */
    release_page_functions( webview, frame_id, args, functions );
done:
    free( origin );

    TRACE( "%s.%s(%s) -> %#lx %s\n", debugstr_a( name ), debugstr_a( member ), debugstr_a( args ), hr,
           debugstr_a( SUCCEEDED(hr) ? result : error ) );
    if (hr != S_FALSE)   /* a method that goes on is answered once it ends */
    {
        msg_start( &w, WV2_HOST_OBJECT_RESULT, msg->view, msg->req );
        msg_add_int( &w, SUCCEEDED(hr) );
        msg_add_str( &w, SUCCEEDED(hr) ? result : (error ? error : "error") );
        host_send( webview->host, &w );
    }
    free( name );
    free( member );
    free( args );
    free( result );
    free( error );
}

static void script_result( struct webview *webview, const struct msg *msg )
{
    struct script_request *request;
    WCHAR *result;

    LIST_FOR_EACH_ENTRY( request, &webview->script_requests, struct script_request, entry )
    {
        if (request->req != msg->req) continue;
        list_remove( &request->entry );
        message_delivered();
        if (request->execute && request->with_result)
        {
            BOOL ok = !!msg_int( msg, 0 );
            WCHAR *text = msg_wstr( msg, 1 );
            WCHAR *name = msg->count > 2 ? msg_wstr( msg, 2 ) : NULL;
            UINT32 line = msg->count > 3 ? (UINT32)msg_int( msg, 3 ) : 0;
            UINT32 column = msg->count > 4 ? (UINT32)msg_int( msg, 4 ) : 0;
            WCHAR *details = msg->count > 5 ? msg_wstr( msg, 5 ) : NULL;
            ICoreWebView2ExecuteScriptResult *script_res = NULL;
            HRESULT hr = execute_script_result_create_ex( ok, ok ? text : L"null", text, name, line, column,
                                                          details, &script_res );
            ICoreWebView2ExecuteScriptWithResultCompletedHandler_Invoke(
                    (ICoreWebView2ExecuteScriptWithResultCompletedHandler *)request->handler,
                    SUCCEEDED(hr) ? S_OK : hr, script_res );
            if (script_res) ICoreWebView2ExecuteScriptResult_Release( script_res );
            free( text );
            free( name );
            free( details );
            IUnknown_Release( request->handler );
            free( request );
            return;
        }
        if (request->execute)
        {
            /* a script that throws gives null, as with WebView2 */
            result = msg_int( msg, 0 ) ? msg_wstr( msg, 1 ) : wcsdup( L"null" );
            ICoreWebView2ExecuteScriptCompletedHandler_Invoke( (ICoreWebView2ExecuteScriptCompletedHandler *)request->handler,
                                                               S_OK, result );
        }
        else
        {
            result = msg_wstr( msg, 0 );
            ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler_Invoke(
                    (ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler *)request->handler,
                    result && *result ? S_OK : E_FAIL, result );
        }
        free( result );
        IUnknown_Release( request->handler );
        free( request );
        return;
    }
}

static void replace_string( WCHAR **str, WCHAR *value )
{
    free( *str );
    *str = value;
}

static void cdp_result( struct webview *webview, const struct msg *msg )
{
    struct cdp_request *request;
    BOOL ok = !!msg_int( msg, 0 );
    WCHAR *text = msg_wstr( msg, 1 );
    LIST_FOR_EACH_ENTRY( request, &webview->cdp_requests, struct cdp_request, entry )
    {
        if (request->req != msg->req) continue;
        list_remove( &request->entry );
        if (request->handler)
        {
            message_delivered();
            ICoreWebView2CallDevToolsProtocolMethodCompletedHandler_Invoke(
                    (ICoreWebView2CallDevToolsProtocolMethodCompletedHandler *)request->handler,
                    ok ? S_OK : E_INVALIDARG, ok ? text : NULL );
            IUnknown_Release( request->handler );
        }
        free( request );
        break;
    }
    free( text );
}

/* WebResourceResponseView.GetContent: the browser keeps the content of a response the application
 * was told of until the last reference to the view is gone */
static void webview_send_content_drop( struct webview *webview, const char *content )
{
    struct msg_writer w;

    if (webview->closed || !content || !*content) return;
    msg_start( &w, WV2_RESPONSE_CONTENT_DROP, webview->view, 0 );
    msg_add_str( &w, content );
    host_send( webview->host, &w );
}

void webview_response_content_hold( struct webview *webview )
{
    ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
}

void webview_response_content_drop( struct webview *webview, const char *content )
{
    webview_send_content_drop( webview, content );
    ICoreWebView2_29_Release( &webview->ICoreWebView2_19_iface );
}

HRESULT webview_response_content( struct webview *webview, const char *content, IUnknown *handler )
{
    struct content_request *request;
    struct msg_writer w;
    HRESULT hr;

    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!(request = calloc( 1, sizeof(*request) ))) return E_OUTOFMEMORY;
    request->req = host_new_request( webview->host );
    request->handler = handler;
    IUnknown_AddRef( handler );
    list_add_tail( &webview->content_requests, &request->entry );
    msg_start( &w, WV2_RESPONSE_CONTENT, webview->view, request->req );
    msg_add_str( &w, content );
    if (FAILED(hr = host_send( webview->host, &w )))
    {
        list_remove( &request->entry );
        IUnknown_Release( request->handler );
        free( request );
    }
    return hr;
}

static void response_content_result( struct webview *webview, const struct msg *msg )
{
    struct content_request *request;

    LIST_FOR_EACH_ENTRY( request, &webview->content_requests, struct content_request, entry )
    {
        IStream *stream = NULL;
        HRESULT hr = msg_int( msg, 0 ) ? S_OK : HRESULT_FROM_WIN32( ERROR_NO_DATA );

        if (request->req != msg->req) continue;
        list_remove( &request->entry );
        message_delivered();
        if (msg_int( msg, 0 ) == 1 && msg->count > 1)
            hr = stream_from_bytes( msg->fields[1], msg->lengths[1], &stream );
        ICoreWebView2WebResourceResponseViewGetContentCompletedHandler_Invoke(
                (ICoreWebView2WebResourceResponseViewGetContentCompletedHandler *)request->handler, hr, stream );
        if (stream) IStream_Release( stream );
        IUnknown_Release( request->handler );
        free( request );
        return;
    }
}

static void capture_result( struct webview *webview, const struct msg *msg )
{
    struct capture_request *request;
    BOOL ok = !!msg_int( msg, 0 );
    HRESULT hr = E_FAIL;
    LIST_FOR_EACH_ENTRY( request, &webview->capture_requests, struct capture_request, entry )
    {
        if (request->req != msg->req) continue;
        list_remove( &request->entry );
        message_delivered();
        if (ok && msg->count > 1)
        {
            ULONG written = 0;
            hr = IStream_Write( request->stream, msg->fields[1], msg->lengths[1], &written );
            if (SUCCEEDED(hr) && written != msg->lengths[1]) hr = E_FAIL;
        }
        ICoreWebView2CapturePreviewCompletedHandler_Invoke(
                (ICoreWebView2CapturePreviewCompletedHandler *)request->handler, hr );
        IStream_Release( request->stream );
        IUnknown_Release( request->handler );
        free( request );
        break;
    }
}

static void print_result( struct webview *webview, const struct msg *msg )
{
    struct print_request *request;
    BOOL ok = !!msg_int( msg, 0 );
    LIST_FOR_EACH_ENTRY( request, &webview->print_requests, struct print_request, entry )
    {
        if (request->req != msg->req) continue;
        list_remove( &request->entry );
        message_delivered();
        if (request->kind == 0)
        {
            ICoreWebView2PrintToPdfCompletedHandler_Invoke(
                    (ICoreWebView2PrintToPdfCompletedHandler *)request->handler, S_OK, ok );
        }
        else if (request->kind == 1)
        {
            IStream *stream = NULL;
            if (ok && msg->count > 1) stream_from_bytes( msg->fields[1], msg->lengths[1], &stream );
            ICoreWebView2PrintToPdfStreamCompletedHandler_Invoke(
                    (ICoreWebView2PrintToPdfStreamCompletedHandler *)request->handler,
                    ok ? S_OK : E_FAIL, stream );
            if (stream) IStream_Release( stream );
        }
        else
        {
            COREWEBVIEW2_PRINT_STATUS status = ok ? COREWEBVIEW2_PRINT_STATUS_SUCCEEDED
                                                  : COREWEBVIEW2_PRINT_STATUS_OTHER_ERROR;
            if (msg->count > 1 && !ok) status = (COREWEBVIEW2_PRINT_STATUS)msg_int( msg, 1 );
            ICoreWebView2PrintCompletedHandler_Invoke( (ICoreWebView2PrintCompletedHandler *)request->handler,
                    S_OK, status );
        }
        IUnknown_Release( request->handler );
        free( request );
        break;
    }
}

static void favicon_result( struct webview *webview, const struct msg *msg )
{
    struct favicon_request *request;
    BOOL ok = !!msg_int( msg, 0 );
    LIST_FOR_EACH_ENTRY( request, &webview->favicon_requests, struct favicon_request, entry )
    {
        if (request->req != msg->req) continue;
        list_remove( &request->entry );
        message_delivered();
        if (ok && msg->count > 1)
        {
            IStream *stream = NULL;
            if (SUCCEEDED(stream_from_bytes( msg->fields[1], msg->lengths[1], &stream )))
            {
                ICoreWebView2GetFaviconCompletedHandler_Invoke(
                        (ICoreWebView2GetFaviconCompletedHandler *)request->handler, S_OK, stream );
                IStream_Release( stream );
            }
            else ICoreWebView2GetFaviconCompletedHandler_Invoke(
                    (ICoreWebView2GetFaviconCompletedHandler *)request->handler, E_OUTOFMEMORY, NULL );
        }
        else
        {
            IStream *stream = NULL;
            stream_from_bytes( NULL, 0, &stream );
            ICoreWebView2GetFaviconCompletedHandler_Invoke(
                    (ICoreWebView2GetFaviconCompletedHandler *)request->handler, S_OK, stream );
            if (stream) IStream_Release( stream );
        }
        IUnknown_Release( request->handler );
        free( request );
        break;
    }
}

static void cdp_event( struct webview *webview, const struct msg *msg )
{
    struct devtools_receiver *receiver, *next;
    WCHAR *method = msg_wstr( msg, 0 ), *params = msg_wstr( msg, 1 ), *session = msg_wstr( msg, 2 );
    ICoreWebView2DevToolsProtocolEventReceivedEventArgs *args = NULL;

    if (!method || !params || !session) goto done;
    if (FAILED(cdp_event_args_create( params, session, &args ))) goto done;
    LIST_FOR_EACH_ENTRY_SAFE( receiver, next, &webview->devtools_receivers, struct devtools_receiver, entry )
    {
        if (!receiver->event_name || wcscmp( receiver->event_name, method )) continue;
        ICoreWebView2DevToolsProtocolEventReceiver_AddRef( &receiver->iface );
        event_invoke( &receiver->handlers, webview_sender( webview ), (IUnknown *)args );
        ICoreWebView2DevToolsProtocolEventReceiver_Release( &receiver->iface );
    }
    ICoreWebView2DevToolsProtocolEventReceivedEventArgs_Release( args );
done:
    free( method );
    free( params );
    free( session );
}

static void script_dialog_reply_done( void *context, BOOL accept, const WCHAR *result_text )
{
    struct pending_reply *pending = context;
    struct msg_writer w;
    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    msg_add_int( &w, accept );
    msg_add_wstr( &w, result_text ? result_text : L"" );
    host_send( pending->webview->host, &w );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( pending );
}

static void script_dialog_requested( struct webview *webview, const struct msg *msg )
{
    WCHAR *uri = msg_wstr( msg, 1 ), *message = msg_wstr( msg, 2 ), *default_text = msg_wstr( msg, 3 );
    COREWEBVIEW2_SCRIPT_DIALOG_KIND kind = (COREWEBVIEW2_SCRIPT_DIALOG_KIND)msg_int( msg, 0 );
    struct pending_reply *pending = NULL;
    ICoreWebView2ScriptDialogOpeningEventArgs *args = NULL;

    if (event_has_handlers( &webview->script_dialog_opening ) && (pending = malloc( sizeof(*pending) )))
    {
        pending->webview = webview;
        pending->view = msg->view;
        pending->req = msg->req;
        ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
        if (SUCCEEDED(script_dialog_args_create( uri, kind, message, default_text, script_dialog_reply_done,
                                                 pending, &args )))
        {
            event_invoke( &webview->script_dialog_opening, webview_sender( webview ), (IUnknown *)args );
            script_dialog_args_complete( args );
            ICoreWebView2ScriptDialogOpeningEventArgs_Release( args );
            goto done;
        }
        script_dialog_reply_done( pending, kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT, default_text );
    }
    else
    {
        struct msg_writer w;
        BOOL accept = kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT;
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, accept );
        msg_add_wstr( &w, default_text ? default_text : L"" );
        host_send( webview->host, &w );
    }
done:
    free( uri );
    free( message );
    free( default_text );
}

static void permission_reply_done( void *context, COREWEBVIEW2_PERMISSION_STATE state, BOOL handled, BOOL saves )
{
    struct pending_reply *pending = context;
    struct msg_writer w;
    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    msg_add_int( &w, state );
    msg_add_int( &w, handled );
    msg_add_int( &w, saves );
    host_send( pending->webview->host, &w );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( pending );
}

static void screen_capture_done( void *context, BOOL cancel )
{
    struct pending_reply *pending = context;
    struct msg_writer w;
    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    msg_add_int( &w, cancel );
    host_send( pending->webview->host, &w );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( pending );
}

/* WV2_SCREEN_CAPTURE_STARTING: frame id, frame URL; the reply says whether to cancel */
static void screen_capture_requested( struct webview *webview, const struct msg *msg )
{
    UINT32 frame_id = (UINT32)msg_int( msg, 0 );
    WCHAR *source = msg_wstr( msg, 1 );
    const WCHAR *name = frame_id ? frame_obj_name( &webview->frames, frame_id ) : L"";
    struct pending_reply *pending = malloc( sizeof(*pending) );

    if (!pending)
    {
        struct msg_writer w;
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, 0 );
        host_send( webview->host, &w );
        free( source );
        return;
    }
    pending->webview = webview;
    pending->view = msg->view;
    pending->req = msg->req;
    ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
    screen_capture_starting( &webview->frames, frame_id, &webview->screen_capture_starting, webview_sender( webview ),
                             name, source, screen_capture_done, pending );
    free( source );
}

static void permission_requested( struct webview *webview, const struct msg *msg )
{
    COREWEBVIEW2_PERMISSION_KIND kind = (COREWEBVIEW2_PERMISSION_KIND)msg_int( msg, 0 );
    WCHAR *uri = msg_wstr( msg, 1 );
    BOOL user_initiated = !!msg_int( msg, 2 );
    UINT32 frame_id = msg->count > 3 ? (UINT32)msg_int( msg, 3 ) : 0;
    BOOL has_handlers = frame_id ? frame_obj_has_permission_handlers( &webview->frames, frame_id )
                                 : event_has_handlers( &webview->permission_requested );
    struct pending_reply *pending = NULL;
    ICoreWebView2PermissionRequestedEventArgs *args = NULL;

    if (has_handlers && (pending = malloc( sizeof(*pending) )))
    {
        pending->webview = webview;
        pending->view = msg->view;
        pending->req = msg->req;
        ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
        if (SUCCEEDED(permission_args_create( uri, kind, user_initiated, permission_reply_done, pending, &args )))
        {
            if (frame_id)
                frame_obj_permission_requested( &webview->frames, frame_id, (IUnknown *)args );
            else
                event_invoke( &webview->permission_requested, webview_sender( webview ), (IUnknown *)args );
            permission_args_complete( args );
            ICoreWebView2PermissionRequestedEventArgs_Release( args );
            goto done;
        }
        permission_reply_done( pending, COREWEBVIEW2_PERMISSION_STATE_DEFAULT, FALSE, TRUE );
    }
    else
    {
        struct msg_writer w;
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, COREWEBVIEW2_PERMISSION_STATE_DEFAULT );
        msg_add_int( &w, 0 );
        msg_add_int( &w, 1 );
        host_send( webview->host, &w );
    }
done:
    free( uri );
}

static void download_reply( struct pending_reply *pending, BOOL cancel, BOOL handled, const WCHAR *result_path );

struct download_security
{
    struct pending_reply *pending;
    BOOL handled;
    WCHAR *path;
};

static void download_security_done( void *context, BOOL cancel )
{
    struct download_security *check = context;
    download_reply( check->pending, cancel, check->handled, check->path );
    free( check->path );
    free( check );
}

static void download_starting_reply_done( void *context, BOOL cancel, BOOL handled, const WCHAR *result_path )
{
    struct pending_reply *pending = context;
    struct webview *webview = pending->webview;
    struct download_security *check = NULL;

    /* the file's security check, as before Edge saves a download */
    if (!cancel && result_path && *result_path && event_has_handlers( &webview->save_file_security_check_starting ) &&
        (check = calloc( 1, sizeof(*check) )) && !(check->path = wcsdup( result_path )))
    {
        free( check );
        check = NULL;
    }
    if (check)
    {
        check->pending = pending;
        check->handled = handled;
        save_security_check( &webview->save_file_security_check_starting, webview_sender( webview ),
                             webview->source, result_path, download_security_done, check );
        return;
    }
    download_reply( pending, cancel, handled, result_path );
}

/* The file for the browser, whose folder is made. NULL: there can be none */
static char *download_unix_path( const WCHAR *path )
{
    WCHAR *full, *name = NULL;
    char *unix_path = NULL;
    DWORD len;

    if (!path || !*path || !(len = GetFullPathNameW( path, 0, NULL, NULL ))) return NULL;
    if (!(full = malloc( len * sizeof(WCHAR) ))) return NULL;
    if (GetFullPathNameW( path, len, full, &name ) < len && name && *name)
    {
        WCHAR first = *name;
        *name = 0;
        SHCreateDirectoryExW( NULL, full, NULL );
        *name = first;
        unix_path = wine_get_unix_file_name( full );
    }
    free( full );
    return unix_path;
}

/* Where the suggested name's number goes: before ".txt", and before all of ".tar.gz" */
static const WCHAR *download_name_extension( const WCHAR *name )
{
    const WCHAR *ext = wcsrchr( name, '.' );
    if (!ext || ext == name) return name + wcslen( name );
    if (ext - name > 4 && !wcsnicmp( ext - 4, L".tar", 4 )) ext -= 4;
    return ext;
}

/* A file in the folder that is not there yet. With reserve it is made, empty: no other download, of
 * this or another application, gets the name. */
static WCHAR *download_free_path( struct webview *webview, INT64 id, const WCHAR *folder, const WCHAR *suggested, BOOL reserve )
{
    static const WCHAR *devices[] = { L"con", L"prn", L"aux", L"nul", L"com", L"lpt", L"conin$", L"conout$" };
    WCHAR *name, *path, *p;
    const WCHAR *ext, *sep;
    size_t len = wcslen( folder ), size;
    UINT i;

    if (!suggested || !*suggested) suggested = L"download";
    if (!(name = malloc( (wcslen( suggested ) + 2) * sizeof(WCHAR) ))) return NULL;
    wcscpy( name, suggested );
    for (i = 0; i < ARRAY_SIZE(devices); i++)
    {
        /* "NUL.txt" is no file on Windows, nor is "COM1" */
        size_t digit = i == 4 || i == 5, end = wcslen( devices[i] ) + digit;
        if (wcsnicmp( name, devices[i], end - digit ) || (digit && !(name[3] >= '0' && name[3] <= '9'))) continue;
        if (name[end] && name[end] != '.' && name[end] != ' ') continue;
        *name = '_';
        wcscpy( name + 1, suggested );
        break;
    }
    for (p = name; *p; p++) if (*p < 32 || wcschr( L"\\/:*?\"<>|", *p )) *p = '_';
    while (p > name && (p[-1] == ' ' || p[-1] == '.')) *--p = 0;
    if (!*name) wcscpy( name, L"_" );   /* it was not empty */
    ext = download_name_extension( name );
    size = len + wcslen( name ) + 16;
    if (!(path = malloc( size * sizeof(WCHAR) )))
    {
        free( name );
        return NULL;
    }
    sep = len && (folder[len - 1] == '\\' || folder[len - 1] == '/') ? L"" : L"\\";
    if (reserve) SHCreateDirectoryExW( NULL, folder, NULL );
    for (i = 0; i < 10000; i++)
    {
        if (!i) swprintf( path, size, L"%ls%ls%ls", folder, sep, name );
        else swprintf( path, size, L"%ls%ls%.*ls (%u)%ls", folder, sep, (int)(ext - name), name, i, ext );
        if (reserve)
        {
            HANDLE file = CreateFileW( path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       NULL, CREATE_NEW, 0, NULL );
            if (file != INVALID_HANDLE_VALUE)
            {
                CloseHandle( file );
                break;
            }
            if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS &&
                GetFileAttributesW( path ) == INVALID_FILE_ATTRIBUTES) i = 10000;   /* there can be none */
        }
        else if (GetFileAttributesW( path ) == INVALID_FILE_ATTRIBUTES &&
                 !download_path_taken( &webview->downloads, id, path )) break;
    }
    free( name );
    if (i < 10000) return path;
    free( path );
    return NULL;
}

/* Where a download goes unless the application says otherwise: the profile's folder */
static WCHAR *download_default_path( struct webview *webview, INT64 id, const WCHAR *suggested, BOOL reserve )
{
    ICoreWebView2Profile *profile = NULL;
    WCHAR *folder = NULL, *path = NULL;

    if (SUCCEEDED(ICoreWebView2_29_get_Profile( &webview->ICoreWebView2_19_iface, &profile )) && profile)
    {
        ICoreWebView2Profile_get_DefaultDownloadFolderPath( profile, &folder );
        ICoreWebView2Profile_Release( profile );
    }
    if (folder) path = download_free_path( webview, id, folder, suggested, reserve );
    CoTaskMemFree( folder );
    if (path) return path;
    /* that folder cannot be written to, or is on a drive that is gone */
    folder = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath( &FOLDERID_Downloads, KF_FLAG_CREATE, NULL, &folder )) && folder)
        path = download_free_path( webview, id, folder, suggested, reserve );
    CoTaskMemFree( folder );
    return path;
}

/* The files of downloads that have not ended, by their Windows names. The browser reports Unix
 * names, and those lead elsewhere in a folder that is a link, as Downloads often is. */
struct download_file
{
    struct list entry;
    INT64 id;
    WCHAR path[1];
};

static void download_file_end( struct download_file *file )
{
    list_remove( &file->entry );
    free( file );
}

static struct download_file *download_file_find( struct webview *webview, INT64 id )
{
    struct download_file *file;
    LIST_FOR_EACH_ENTRY( file, &webview->download_files, struct download_file, entry )
        if (file->id == id) return file;
    return NULL;
}

static void download_file_add( struct webview *webview, INT64 id, const WCHAR *path )
{
    DWORD len = GetFullPathNameW( path, 0, NULL, NULL );
    struct download_file *file = download_file_find( webview, id );
    if (file) download_file_end( file );   /* resumed, with a new name */
    if (!len || !(file = malloc( sizeof(*file) + len * sizeof(WCHAR) ))) return;
    if (GetFullPathNameW( path, len, file->path, NULL ) >= len)
    {
        free( file );
        return;
    }
    file->id = id;
    list_add_tail( &webview->download_files, &file->entry );
}

static void download_reply( struct pending_reply *pending, BOOL cancel, BOOL handled, const WCHAR *result_path )
{
    struct msg_writer w;
    struct pending_download *download = CONTAINING_RECORD( pending, struct pending_download, reply );
    char *unix_path = NULL;
    BOOL reserved = FALSE;

    if (pending->webview->closed) cancel = TRUE;   /* no file for it any more */
    if (!cancel && result_path && download->default_path && !wcscmp( result_path, download->default_path ) &&
        !download->dialog)
    {
        WCHAR *path = download_default_path( pending->webview, download->id, download->suggested, TRUE );
        if (path && (unix_path = download_unix_path( path )))
        {
            download_file_add( pending->webview, download->id, path );
            reserved = TRUE;   /* the host takes the empty file away if nothing comes of the download */
        }
        else if (path) DeleteFileW( path );
        free( path );
    }
    /* without a folder there is only the page's name: not into the current directory */
    else if (!cancel && (download->default_path || (result_path && wcspbrk( result_path, L"\\/" ))))
    {
        unix_path = download_unix_path( result_path );
        /* what the user chooses in a dialog is only known from the browser */
        if (unix_path && !download->dialog) download_file_add( pending->webview, download->id, result_path );
    }

    if (!cancel && !unix_path) ERR( "no file for a download at %s\n", debugstr_w( result_path ) );
    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    msg_add_int( &w, cancel || !unix_path );
    msg_add_int( &w, handled );
    msg_add_str( &w, unix_path ? unix_path : "" );
    msg_add_int( &w, download->dialog );
    msg_add_int( &w, reserved );
    HeapFree( GetProcessHeap(), 0, unix_path );
    host_send( pending->webview->host, &w );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( download->suggested );
    free( download->default_path );
    free( download );
}

static WCHAR *host_unix_path_to_dos( const WCHAR *path )
{
    WCHAR *converted, *copy;
    char *utf8;
    if (!path || path[0] != '/') return NULL;
    if (!(utf8 = wstr_to_utf8( path ))) return NULL;
    converted = wine_get_dos_file_name( utf8 );
    free( utf8 );
    if (!converted) return NULL;
    copy = wcsdup( converted );
    HeapFree( GetProcessHeap(), 0, converted );
    return copy;
}

static void download_starting_requested( struct webview *webview, const struct msg *msg )
{
    INT64 id = msg_int( msg, 0 );
    WCHAR *uri = msg_wstr( msg, 1 ), *suggested = msg_wstr( msg, 2 ), *full_path = msg_wstr( msg, 3 );
    INT64 total = msg_int( msg, 4 );
    WCHAR *mime = msg_wstr( msg, 5 ), *disposition = msg_wstr( msg, 6 ), *path;
    struct pending_download *pending;
    BOOL handlers = event_has_handlers( &webview->download_starting );
    ICoreWebView2DownloadStartingEventArgs *args = NULL;

    /* the browser's is a Unix path, or only a name */
    free( full_path );
    path = full_path = download_default_path( webview, id, suggested, FALSE );

    if ((pending = calloc( 1, sizeof(*pending) )))
    {
        pending->reply.webview = webview;
        pending->reply.view = msg->view;
        pending->reply.req = msg->req;
        pending->id = id;
        pending->dialog = !handlers && msg_int( msg, 7 );
        pending->suggested = suggested;
        pending->default_path = path;
        suggested = full_path = NULL;
        ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
        if (handlers && SUCCEEDED(download_starting_args_create( webview->host, webview->view, &webview->downloads, id,
                uri, pending->suggested, path, total, mime, disposition, download_starting_reply_done, &pending->reply, &args )))
        {
            event_invoke( &webview->download_starting, webview_sender( webview ), (IUnknown *)args );
            download_starting_args_complete( args );
            ICoreWebView2DownloadStartingEventArgs_Release( args );
            goto done;
        }
        download_starting_reply_done( &pending->reply, FALSE, FALSE, path );
    }
    else
    {
        struct msg_writer w;
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, 1 );
        host_send( webview->host, &w );
    }
done:
    free( uri ); free( suggested ); free( full_path ); free( mime ); free( disposition );
}

static void webview_clear_menu_items( struct webview *webview )
{
    UINT i;
    for (i = 0; i < webview->last_menu_item_count; i++)
        if (webview->last_menu_items[i]) ICoreWebView2ContextMenuItem_Release( webview->last_menu_items[i] );
    free( webview->last_menu_items );
    webview->last_menu_items = NULL;
    webview->last_menu_item_count = 0;
}

static void context_menu_reply_done( void *context, BOOL handled, INT32 selected_command_id,
                                     ICoreWebView2ContextMenuRequestedEventArgs *requested_args )
{
    struct pending_reply *pending = context;
    struct msg_writer w;
    BYTE *blob = NULL;
    UINT blob_size = 0;

    if (!handled && requested_args)
    {
        webview_clear_menu_items( pending->webview );
        context_menu_args_snapshot_items( requested_args, &pending->webview->last_menu_items,
                                          &pending->webview->last_menu_item_count );
        blob = context_menu_args_serialize_items( requested_args, &blob_size );
    }
    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    msg_add_int( &w, handled );
    msg_add_int( &w, selected_command_id );
    if (!handled && blob) msg_add( &w, blob, blob_size );
    host_send( pending->webview->host, &w );
    free( blob );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( pending );
}

static void context_menu_command( struct webview *webview, INT32 command_id )
{
    UINT i;
    for (i = 0; i < webview->last_menu_item_count; i++)
    {
        INT32 item_id = -1;
        ICoreWebView2ContextMenuItem *item = webview->last_menu_items[i];
        if (!item) continue;
        ICoreWebView2ContextMenuItem_get_CommandId( item, &item_id );
        if (item_id != command_id) continue;
        context_menu_item_invoke_selected( item );
        break;
    }
}

static void context_menu_requested( struct webview *webview, const struct msg *msg )
{
    POINT location;
    WCHAR *page_uri = msg_wstr( msg, 2 ), *frame_uri = msg_wstr( msg, 3 );
    BOOL editable = !!msg_int( msg, 4 ), main_frame = !!msg_int( msg, 5 );
    WCHAR *link_uri = msg_wstr( msg, 6 ), *link_text = msg_wstr( msg, 7 );
    WCHAR *source_uri = msg_wstr( msg, 8 ), *selection_text = msg_wstr( msg, 9 );
    struct pending_reply *pending = NULL;
    ICoreWebView2ContextMenuRequestedEventArgs *args = NULL;

    location.x = (LONG)msg_int( msg, 0 );
    location.y = (LONG)msg_int( msg, 1 );
    webview_clear_menu_items( webview );
    if (event_has_handlers( &webview->context_menu_requested ) && (pending = malloc( sizeof(*pending) )))
    {
        pending->webview = webview;
        pending->view = msg->view;
        pending->req = msg->req;
        ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
        if (SUCCEEDED(context_menu_args_create( location, page_uri, frame_uri, editable, main_frame,
                link_uri, link_text, source_uri, selection_text,
                msg->count > 11 ? (int)msg_int( msg, 11 ) : 0,
                msg->count > 10 ? msg->fields[10] : NULL, msg->count > 10 ? msg->lengths[10] : 0,
                context_menu_reply_done, pending, &args )))
        {
            event_invoke( &webview->context_menu_requested, webview_sender( webview ), (IUnknown *)args );
            context_menu_args_complete( args );
            ICoreWebView2ContextMenuRequestedEventArgs_Release( args );
            goto done;
        }
        context_menu_reply_done( pending, FALSE, -1, NULL );
    }
    else
    {
        struct msg_writer w;
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, 0 );
        msg_add_int( &w, -1 );
        host_send( webview->host, &w );
    }
done:
    free( page_uri ); free( frame_uri ); free( link_uri ); free( link_text );
    free( source_uri ); free( selection_text );
}

static void basic_auth_reply_done( void *context, BOOL cancel, const WCHAR *user_name, const WCHAR *password )
{
    struct pending_reply *pending = context;
    struct msg_writer w;
    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    msg_add_int( &w, cancel );
    msg_add_wstr( &w, user_name ? user_name : L"" );
    msg_add_wstr( &w, password ? password : L"" );
    host_send( pending->webview->host, &w );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( pending );
}

static void basic_auth_requested( struct webview *webview, const struct msg *msg )
{
    WCHAR *uri = msg_wstr( msg, 0 ), *challenge = msg_wstr( msg, 1 );
    struct pending_reply *pending = NULL;
    ICoreWebView2BasicAuthenticationRequestedEventArgs *args = NULL;

    if (event_has_handlers( &webview->basic_authentication_requested ) && (pending = malloc( sizeof(*pending) )))
    {
        pending->webview = webview;
        pending->view = msg->view;
        pending->req = msg->req;
        ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
        if (SUCCEEDED(basic_auth_args_create( uri, challenge, basic_auth_reply_done, pending, &args )))
        {
            event_invoke( &webview->basic_authentication_requested, webview_sender( webview ), (IUnknown *)args );
            basic_auth_args_complete( args );
            ICoreWebView2BasicAuthenticationRequestedEventArgs_Release( args );
            goto done;
        }
        basic_auth_reply_done( pending, TRUE, L"", L"" );
    }
    else
    {
        struct msg_writer w;
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, 1 );
        msg_add_wstr( &w, L"" );
        msg_add_wstr( &w, L"" );
        host_send( webview->host, &w );
    }
done:
    free( uri );
    free( challenge );
}

static void frame_created( struct webview *webview, const struct msg *msg )
{
    UINT32 id = (UINT32)msg_int( msg, 0 );
    UINT32 parent = msg->count > 3 ? (UINT32)msg_int( msg, 3 ) : 0;
    WCHAR *name = msg_wstr( msg, 1 );
    ICoreWebView2Frame *frame = NULL;
    if (SUCCEEDED(frame_obj_create( webview, webview->host, webview->view, &webview->frames, id, name, &frame )))
    {
        ICoreWebView2FrameCreatedEventArgs *args = NULL;
        if (SUCCEEDED(frame_created_args_create( frame, &args )))
        {
            /* nested frames are reported on their parent frame only, as in Edge */
            if (parent) frame_obj_child_created( &webview->frames, parent, (IUnknown *)args );
            else event_invoke( &webview->frame_created, webview_sender( webview ), (IUnknown *)args );
            ICoreWebView2FrameCreatedEventArgs_Release( args );
        }
        ICoreWebView2Frame_Release( frame );
    }
    free( name );
}

static void server_cert_reply_done( void *context, COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION action )
{
    struct pending_reply *pending = context;
    struct msg_writer w;
    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    msg_add_int( &w, action );
    host_send( pending->webview->host, &w );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( pending );
}

static void server_cert_error_detected( struct webview *webview, const struct msg *msg )
{
    WCHAR *uri = msg_wstr( msg, 0 );
    COREWEBVIEW2_WEB_ERROR_STATUS status = (COREWEBVIEW2_WEB_ERROR_STATUS)msg_int( msg, 1 );
    struct pending_reply *pending = NULL;
    ICoreWebView2ServerCertificateErrorDetectedEventArgs *args = NULL;

    if (event_has_handlers( &webview->server_certificate_error_detected ) && (pending = malloc( sizeof(*pending) )))
    {
        pending->webview = webview;
        pending->view = msg->view;
        pending->req = msg->req;
        ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
        if (SUCCEEDED(server_cert_args_create( uri, status, msg, server_cert_reply_done, pending, &args )))
        {
            event_invoke( &webview->server_certificate_error_detected, webview_sender( webview ), (IUnknown *)args );
            server_cert_args_complete( args );
            ICoreWebView2ServerCertificateErrorDetectedEventArgs_Release( args );
            goto done;
        }
        server_cert_reply_done( pending, COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL );
    }
    else
    {
        struct msg_writer w;
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL );
        host_send( webview->host, &w );
    }
done:
    free( uri );
}

static void client_cert_args_reply_done( void *context, BOOL cancel, BOOL handled,
        ICoreWebView2ClientCertificate *selected )
{
    struct pending_reply *pending = context;
    struct msg_writer w;
    msg_start( &w, WV2_REPLY, pending->view, pending->req );
    msg_add_int( &w, cancel );
    msg_add_int( &w, handled );
    msg_add_int( &w, selected ? client_certificate_get_index( selected ) : -1 );
    host_send( pending->webview->host, &w );
    ICoreWebView2_29_Release( &pending->webview->ICoreWebView2_19_iface );
    free( pending );
}

/* Links for other applications. As in WebView2 nothing is opened without asking the user, and
 * only what an application is registered for. */

struct external_uri
{
    HWND owner;
    BOOL user_initiated;
    WCHAR *page;            /* origin of the page in the WebView */
    HMODULE module;         /* keeps this DLL while the question is open */
    WCHAR uri[1];
};

static LONG external_uri_asking;        /* one question at a time */
static LONG external_uri_asked;         /* and after one, none that the user did not cause */

static BOOL external_uri_has_application( const WCHAR *uri )
{
    /* addresses of files and of Windows itself, which Chromium never hands over either */
    static const WCHAR * const denied[] = { L"afp", L"data", L"disk", L"disks", L"file", L"hcp", L"ie.http",
        L"javascript", L"mk", L"ms-cxh", L"ms-cxh-full", L"ms-help", L"nntp", L"res", L"search", L"search-ms",
        L"shell", L"vbscript", L"view-source", L"vnd.ms.radio" };
    const WCHAR *colon = wcschr( uri, ':' );
    WCHAR scheme[64];
    DWORD size = 0;
    UINT i;
    HKEY key;
    BOOL protocol;

    if (!colon || colon - uri < 2 || colon - uri >= ARRAY_SIZE(scheme)) return FALSE;   /* c: is a drive */
    memcpy( scheme, uri, (colon - uri) * sizeof(WCHAR) );
    scheme[colon - uri] = 0;
    for (i = 0; i < ARRAY_SIZE(denied); i++) if (!wcsicmp( scheme, denied[i] )) return FALSE;
    /* the names of file types are keys at the same place: only what says it is a protocol. Wine
     * registers these two without saying so. */
    if (RegOpenKeyExW( HKEY_CLASSES_ROOT, scheme, 0, KEY_READ, &key )) return FALSE;
    protocol = !RegQueryValueExW( key, L"URL Protocol", NULL, NULL, NULL, NULL ) ||
               !wcsicmp( scheme, L"mailto" ) || !wcsicmp( scheme, L"ftp" );
    RegCloseKey( key );
    return protocol && SUCCEEDED(AssocQueryStringW( ASSOCF_IS_PROTOCOL, ASSOCSTR_COMMAND, scheme, NULL, NULL, &size )) && size > 1;
}

static DWORD WINAPI external_uri_thread( void *param )
{
    struct external_uri *ext = param;
    WCHAR text[1024], scheme[64], application[128];
    DWORD size = ARRAY_SIZE(application);
    HMODULE module = ext->module;
    size_t len = wcslen( ext->page );

    lstrcpynW( scheme, ext->uri, min( ARRAY_SIZE(scheme), wcschr( ext->uri, ':' ) - ext->uri + 1 ) );
    /* winebrowser hands it to the desktop, which knows the application */
    if (FAILED(AssocQueryStringW( ASSOCF_IS_PROTOCOL, ASSOCSTR_FRIENDLYAPPNAME, scheme, NULL, application, &size )) ||
        !application[0] || !wcsicmp( application, L"winebrowser" ))
        swprintf( application, ARRAY_SIZE(application), L"the application for %s links", scheme );
    /* The page's own address, also when a frame in it is behind this: a frame can be anyone's. Of
     * a long one the end says whose it is. */
    swprintf( text, ARRAY_SIZE(text), L"%s%s%s wants to open %s.\n\n%.300s%s", len ? L"The page at " : L"This page",
              len > 200 ? L"..." : L"", len > 200 ? ext->page + len - 200 : ext->page,
              application, ext->uri, wcslen( ext->uri ) > 300 ? L"..." : L"" );
    if (MessageBoxW( ext->owner, text, L"Open another application?",
                     MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONQUESTION | MB_SETFOREGROUND ) == IDOK)
    {
        CoInitializeEx( NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE );
        if ((INT_PTR)ShellExecuteW( ext->owner, NULL, ext->uri, NULL, NULL, SW_SHOWNORMAL ) <= 32)
            WARN( "can't open %s\n", debugstr_w( ext->uri ) );
        CoUninitialize();
    }
    InterlockedExchange( &external_uri_asking, 0 );
    free( ext->page );
    free( ext );
    if (module) FreeLibraryAndExitThread( module, 0 );
    return 0;
}

static void external_uri_done( void *context, BOOL cancel )
{
    struct external_uri *ext = context;
    HANDLE thread;

    if (!cancel && !InterlockedCompareExchange( &external_uri_asking, 1, 0 ))
    {
        GetModuleHandleExW( GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (const WCHAR *)external_uri_thread, &ext->module );
        if ((!InterlockedExchange( &external_uri_asked, 1 ) || ext->user_initiated) &&
            (thread = CreateThread( NULL, 0, external_uri_thread, ext, 0, NULL )))
        {
            CloseHandle( thread );
            return;
        }
        if (ext->module) FreeLibrary( ext->module );
        InterlockedExchange( &external_uri_asking, 0 );
    }
    free( ext->page );
    free( ext );
}

/* as Chromium hands addresses over: nothing in them ends an argument of a command line */
static WCHAR *external_uri_escape( const WCHAR *uri, WCHAR *out )
{
    static const WCHAR hex[] = L"0123456789ABCDEF";

    for (; *uri; uri++)
    {
        if (*uri > ' ' && *uri < 0x7f && *uri != '"' && *uri != '\\' && *uri != '`' && *uri != '<' && *uri != '>' &&
            *uri != '^' && *uri != '|' && *uri != '\'') *out++ = *uri;
        else if (*uri < 0x80)
        {
            *out++ = '%';
            *out++ = hex[*uri >> 4];
            *out++ = hex[*uri & 15];
        }
    }
    *out = 0;
    return out;
}

static void external_uri_requested( struct webview *webview, const struct msg *msg )
{
    WCHAR *uri = msg_wstr( msg, 0 ), *origin = msg_wstr( msg, 1 ), *page = msg_wstr( msg, 3 );
    ICoreWebView2LaunchingExternalUriSchemeEventArgs *args;
    struct external_uri *ext;

    if (!uri || !origin || !page || !external_uri_has_application( uri ) ||
        !(ext = calloc( 1, offsetof( struct external_uri, uri[3 * wcslen( uri ) + 1] ) )))
    {
        free( uri );
        free( origin );
        free( page );
        return;
    }
    external_uri_escape( uri, ext->uri );
    ext->owner = webview->controller ? GetAncestor( controller_window( webview->controller ), GA_ROOT ) : NULL;
    ext->page = page;
    ext->user_initiated = !!msg_int( msg, 2 );
    if (!event_has_handlers( &webview->launching_external_uri_scheme )) external_uri_done( ext, FALSE );
    else if (SUCCEEDED(external_uri_args_create( uri, origin, ext->user_initiated, external_uri_done, ext, &args )))
    {
        event_invoke( &webview->launching_external_uri_scheme, webview_sender( webview ), (IUnknown *)args );
        external_uri_args_complete( args );
        ICoreWebView2LaunchingExternalUriSchemeEventArgs_Release( args );
    }
    else external_uri_done( ext, TRUE );
    free( uri );
    free( origin );
}

static void client_cert_requested( struct webview *webview, const struct msg *msg )
{
    struct pending_reply *pending = NULL;
    ICoreWebView2ClientCertificateRequestedEventArgs *args = NULL;

    if (event_has_handlers( &webview->client_certificate_requested ) && (pending = malloc( sizeof(*pending) )))
    {
        pending->webview = webview;
        pending->view = msg->view;
        pending->req = msg->req;
        ICoreWebView2_29_AddRef( &webview->ICoreWebView2_19_iface );
        if (SUCCEEDED(client_cert_args_create( msg, client_cert_args_reply_done, pending, &args )))
        {
            event_invoke( &webview->client_certificate_requested, webview_sender( webview ), (IUnknown *)args );
            client_cert_args_complete( args );
            ICoreWebView2ClientCertificateRequestedEventArgs_Release( args );
            goto done;
        }
        client_cert_args_reply_done( pending, FALSE, FALSE, NULL );
    }
    else
    {
        struct msg_writer w;
        msg_start( &w, WV2_REPLY, msg->view, msg->req );
        msg_add_int( &w, 0 );
        msg_add_int( &w, 0 );
        msg_add_int( &w, -1 );
        host_send( webview->host, &w );
    }
done:
    ;
}

static void resource_response( struct webview *webview, const struct msg *msg )
{
    WCHAR *url = msg_wstr( msg, 0 ), *method = msg_wstr( msg, 1 ), *req_headers = msg_wstr( msg, 2 );
    int status = (int)msg_int( msg, 3 );
    WCHAR *reason = msg_wstr( msg, 4 ), *resp_headers = msg_wstr( msg, 5 );
    char *content_id = msg_str( msg, 6 );
    IStream *content = msg_stream( msg, 7 );
    ICoreWebView2WebResourceRequest *request = NULL;
    ICoreWebView2WebResourceResponseView *view = NULL;
    ICoreWebView2WebResourceResponseReceivedEventArgs *args = NULL;

    if (!event_has_handlers( &webview->web_resource_response_received ))
    {
        webview_send_content_drop( webview, content_id );
        goto done;
    }
    if (SUCCEEDED(web_resource_request_create( url, method, content, req_headers, &request )))
    {
        if (SUCCEEDED(web_resource_response_view_create( resp_headers, status, reason, webview, content_id, &view )))
        {
            if (SUCCEEDED(web_resource_response_received_args_create( request, view, &args )))
            {
                event_invoke( &webview->web_resource_response_received, webview_sender( webview ), (IUnknown *)args );
                ICoreWebView2WebResourceResponseReceivedEventArgs_Release( args );
            }
            ICoreWebView2WebResourceResponseView_Release( view );
        }
        ICoreWebView2WebResourceRequest_Release( request );
    }
done:
    if (content) IStream_Release( content );
    free( content_id );
    free( url ); free( method ); free( req_headers ); free( reason ); free( resp_headers );
}

static void webview_send_event_flags( struct webview *webview )
{
    struct msg_writer w;
    UINT flags = 0;
    /* ScriptDialogOpening replaces the default dialogs only when they are turned off */
    if (!settings_flag( webview->settings, SETTING_DEFAULT_SCRIPT_DIALOGS ))
        flags |= event_has_handlers( &webview->script_dialog_opening ) ? 1 : 4096;
    if (event_has_handlers( &webview->permission_requested ) ||
        frames_have_permission_handlers( &webview->frames )) flags |= 2;
    if (event_has_handlers( &webview->download_starting )) flags |= 4;
    if (event_has_handlers( &webview->context_menu_requested )) flags |= 8;
    if (event_has_handlers( &webview->basic_authentication_requested )) flags |= 16;
    if (event_has_handlers( &webview->server_certificate_error_detected )) flags |= 32;
    if (event_has_handlers( &webview->client_certificate_requested )) flags |= 64;
    if (event_has_handlers( &webview->web_resource_response_received )) flags |= 128;
    if (event_has_handlers( &webview->launching_external_uri_scheme )) flags |= 256;
    if (event_has_handlers( &webview->screen_capture_starting ) ||
        frames_have_screen_capture_handlers( &webview->frames )) flags |= 512;
    if (event_has_handlers( &webview->dedicated_worker_created ) ||
        frames_have_worker_handlers( &webview->frames )) flags |= 1024;
    if (event_has_handlers( &webview->new_window_requested )) flags |= 2048;
    if (event_has_handlers( &webview->process_failed )) flags |= 8192;
    msg_start( &w, WV2_SET_EVENT_FLAGS, webview->view, 0 );
    msg_add_int( &w, flags );
    host_send( webview->host, &w );
}

void webview_handle_message( struct webview *webview, const struct msg *msg )
{
    IUnknown *args;

    switch (msg->type)
    {
    case WV2_NAVIGATION_STARTING:
        navigation_starting( webview, msg );
        break;
    case WV2_SOURCE_CHANGED:
    {
        WCHAR *source = msg_wstr( msg, 0 );
        BOOL same = source && !wcscmp( source, webview->source ? webview->source : L"about:blank" );
        replace_string( &webview->source, source );
        if (!same && (args = (IUnknown *)source_changed_args_create( msg_int( msg, 1 ) != 0 )))
        {
            event_invoke( &webview->source_changed, webview_sender( webview ), args );
            IUnknown_Release( args );
        }
        break;
    }
    case WV2_CONTENT_LOADING:
        release_returned_objects( webview, NULL, 0 );   /* the old document's are gone */
        if ((args = (IUnknown *)content_loading_args_create( msg_navigation_id( webview, msg, 1 ),
                msg->count > 0 && msg_int( msg, 0 ) != 0 )))
        {
            event_invoke( &webview->content_loading, webview_sender( webview ), args );
            IUnknown_Release( args );
        }
        break;
    case WV2_DOM_CONTENT_LOADED:
        if ((args = (IUnknown *)dom_content_loaded_args_create( msg_navigation_id( webview, msg, 0 ) )))
        {
            event_invoke( &webview->dom_content_loaded, webview_sender( webview ), args );
            IUnknown_Release( args );
        }
        break;
    case WV2_NAVIGATION_COMPLETED:
        if ((args = (IUnknown *)navigation_completed_args_create( msg_int( msg, 0 ), msg_int( msg, 1 ), msg_int( msg, 3 ),
                                                                   msg_navigation_id( webview, msg, 2 ) )))
        {
            event_invoke( &webview->navigation_completed, webview_sender( webview ), args );
            IUnknown_Release( args );
        }
        break;
    case WV2_HISTORY_CHANGED:
        if (webview->can_go_back == !!msg_int( msg, 0 ) && webview->can_go_forward == !!msg_int( msg, 1 ) &&
            !msg_int( msg, 2 )) break;
        webview->can_go_back = !!msg_int( msg, 0 );
        webview->can_go_forward = !!msg_int( msg, 1 );
        event_invoke( &webview->history_changed, webview_sender( webview ), NULL );
        break;
    case WV2_WINDOW_CLOSE:
        /* a script can only close a window it opened, or one that has shown nothing else */
        if (webview->opened_by_page || msg_int( msg, 0 ))
            event_invoke( &webview->window_close_requested, webview_sender( webview ), NULL );
        break;
    case WV2_TITLE_CHANGED:
    {
        WCHAR *title = msg_wstr( msg, 0 );
        BOOL same = title && !wcscmp( title, webview->title ? webview->title : L"" );
        replace_string( &webview->title, title );
        if (!same) event_invoke( &webview->document_title_changed, webview_sender( webview ), NULL );
        break;
    }
    case WV2_SCRIPT_RESULT:
    case WV2_REPLY:
        script_result( webview, msg );
        break;
    case WV2_WEB_MESSAGE:
    {
        WCHAR *source = msg_wstr( msg, 0 ), *json = msg_wstr( msg, 1 );
        UINT32 frame_id = msg->count > 2 ? (UINT32)msg_int( msg, 2 ) : 0;
        if (source && json && settings_web_messages( webview->settings ) && (args = (IUnknown *)web_message_args_create( source, json )))
        {
            if (frame_id) frame_obj_web_message( &webview->frames, frame_id, args );
            else event_invoke( &webview->web_message_received, webview_sender( webview ), args );
            IUnknown_Release( args );
        }
        free( source );
        free( json );
        break;
    }
    case WV2_RESOURCE_REQUEST:
        web_resource_requested( webview, msg );
        break;
    case WV2_CDP_RESULT:
        cdp_result( webview, msg );
        break;
    case WV2_CDP_EVENT:
        cdp_event( webview, msg );
        break;
    case WV2_CAPTURE_RESULT:
        capture_result( webview, msg );
        break;
    case WV2_PRINT_RESULT:
        print_result( webview, msg );
        break;
    case WV2_FAVICON_RESULT:
        favicon_result( webview, msg );
        break;
    case WV2_SCRIPT_DIALOG:
        script_dialog_requested( webview, msg );
        break;
    case WV2_PERMISSION_REQUEST:
        permission_requested( webview, msg );
        break;
    case WV2_COOKIES_RESULT:
        cookie_manager_complete_result( webview->host, msg );
        break;
    case WV2_CLEAR_DATA_DONE:
        profile_clear_complete( webview->host, msg );
        break;
    case WV2_SAVE_AS_INFO_RESULT:
    case WV2_SAVE_AS_RESULT:
        if (webview->save_as) save_as_handle_message( webview->save_as, msg );
        break;
    case WV2_NOTIFICATION:
        if (webview->notifications)
            notifications_received( webview->notifications, &webview->notification_received,
                                    webview_sender( webview ), msg );
        break;
    case WV2_SCREEN_CAPTURE_STARTING:
        screen_capture_requested( webview, msg );
        break;
    case WV2_WORKER_CREATED:
        workers_created( &webview->workers, webview->host, webview->view, webview->settings, &webview->frames,
                         &webview->dedicated_worker_created, webview_sender( webview ), msg );
        break;
    case WV2_WORKER_DESTROYED:
        if (!workers_destroyed( &webview->workers, (UINT32)msg_int( msg, 0 ) ))
            profile_worker_message( webview->profile, msg );
        break;
    case WV2_WORKER_MESSAGE:
        if (!workers_message( &webview->workers, msg )) profile_worker_message( webview->profile, msg );
        break;
    case WV2_SW_REGISTRATION:
    case WV2_SW_VERSION:
    case WV2_SW_WORKER:
    case WV2_SHARED_WORKER:
    case WV2_SW_LIST_RESULT:
        profile_worker_message( webview->profile, msg );
        break;
    case WV2_NOTIFICATION_CLOSE:
        if (webview->notifications) notifications_close_requested( webview->notifications, msg );
        break;
    case WV2_FIND_RESULT:
        if (webview->find)
            find_handle_result( webview->find, msg_int( msg, 0 ), msg_int( msg, 1 ), !!msg_int( msg, 2 ) );
        break;
    case WV2_BASIC_AUTH_REQUEST:
        basic_auth_requested( webview, msg );
        break;
    case WV2_FRAME_CREATED:
        frame_created( webview, msg );
        break;
    case WV2_SERVER_CERT_ERROR:
        server_cert_error_detected( webview, msg );
        break;
    case WV2_CLIENT_CERT_REQUEST:
        client_cert_requested( webview, msg );
        break;
    case WV2_LAUNCH_EXTERNAL_URI:
        external_uri_requested( webview, msg );
        break;
    case WV2_RESPONSE_CONTENT_RESULT:
        response_content_result( webview, msg );
        break;
    case WV2_RESOURCE_RESPONSE:
        resource_response( webview, msg );
        break;
    case WV2_FRAME_DESTROYED:
        frame_obj_destroy( &webview->frames, (UINT32)msg_int( msg, 0 ) );
        break;
    case WV2_FRAME_NAME_CHANGED:
    {
        WCHAR *name = msg_wstr( msg, 1 );
        frame_obj_update_name( &webview->frames, (UINT32)msg_int( msg, 0 ), name );
        free( name );
        break;
    }
    case WV2_FRAME_NAVIGATION_STARTING:
    {
        WCHAR *uri = msg_wstr( msg, 1 );
        BOOL cancel;
        messages_hold();
        cancel = frame_obj_navigation_starting( &webview->frames, (UINT32)msg_int( msg, 0 ), uri,
                                                !!msg_int( msg, 2 ), !!msg_int( msg, 3 ),
                                                msg->count > 4 ? msg_int( msg, 4 ) : 0,
                                                &webview->frame_navigation_starting, webview_sender( webview ) );
        messages_unhold();
        free( uri );
        if (msg->req) reply_int( webview, msg, cancel );  /* 0: too late to cancel */
        break;
    }
    case WV2_FRAME_CONTENT_LOADING:
        frame_obj_content_loading( &webview->frames, (UINT32)msg_int( msg, 0 ), msg->count > 1 ? msg_int( msg, 1 ) : 0 );
        break;
    case WV2_FRAME_NAVIGATION_COMPLETED:
        frame_obj_navigation_completed( &webview->frames, (UINT32)msg_int( msg, 0 ), !!msg_int( msg, 1 ),
                                        (int)msg_int( msg, 2 ), msg->count > 3 ? msg_int( msg, 3 ) : 0,
                                        &webview->frame_navigation_completed,
                                        webview_sender( webview ) );
        break;
    case WV2_FRAME_DOM_CONTENT_LOADED:
        frame_obj_dom_content_loaded( &webview->frames, (UINT32)msg_int( msg, 0 ), msg->count > 1 ? msg_int( msg, 1 ) : 0 );
        break;
    case WV2_DOWNLOAD_STARTING:
        download_starting_requested( webview, msg );
        break;
    case WV2_CONTEXT_MENU_REQUEST:
        context_menu_requested( webview, msg );
        break;
    case WV2_CONTEXT_MENU_COMMAND:
        context_menu_command( webview, (INT32)msg_int( msg, 0 ) );
        break;
    case WV2_DOWNLOAD_UPDATED:
    {
        struct download_file *file = download_file_find( webview, msg_int( msg, 0 ) );
        WCHAR *path = msg_wstr( msg, 5 ), *dos_path = file ? wcsdup( file->path ) : host_unix_path_to_dos( path );
        if (dos_path) { free( path ); path = dos_path; }
        /* before a handler can close the WebView */
        if (file && msg_int( msg, 1 ) && !msg_int( msg, 6 )) download_file_end( file );
        download_operation_update( &webview->downloads, msg_int( msg, 0 ),
                (COREWEBVIEW2_DOWNLOAD_STATE)msg_int( msg, 1 ), msg_int( msg, 2 ), msg_int( msg, 3 ),
                (COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON)msg_int( msg, 4 ), path, !!msg_int( msg, 6 ) );
        free( path );
        break;
    }
    case WV2_NEW_WINDOW:
        new_window_requested( webview, msg );
        break;
    case WV2_HOST_OBJECT_CALL:
        host_object_called( webview, msg );
        break;
    case WV2_LOADER_METHOD_ENDED:
        methods_ended( webview );
        break;
    case WV2_PROCESS_FAILED:
        ERR( "the browser engine process is gone\n" );
        webview->closed = TRUE;
        /* nothing asked of it will be answered */
        webview_fail_pending( webview );
        save_as_destroy( webview->save_as );
        webview->save_as = NULL;
        profile_fail_pending( webview->profile, webview->host );
        {
            ICoreWebView2ProcessFailedEventArgs *args = NULL;
            if (SUCCEEDED(process_failed_args_create( COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED,
                    COREWEBVIEW2_PROCESS_FAILED_REASON_UNEXPECTED, 0, L"Browser process exited", NULL, &args )))
            {
                event_invoke( &webview->process_failed, webview_sender( webview ), (IUnknown *)args );
                ICoreWebView2ProcessFailedEventArgs_Release( args );
            }
        }
        break;
    case WV2_CHILD_PROCESS_FAILED:
    {
        ICoreWebView2FrameInfoCollection *frames = NULL;
        ICoreWebView2ProcessFailedEventArgs *args;
        if (msg_int( msg, 0 ) == COREWEBVIEW2_PROCESS_FAILED_KIND_FRAME_RENDER_PROCESS_EXITED)
            frame_info_collection_create( msg, 3, &frames );
        if (SUCCEEDED(process_failed_args_create( msg_int( msg, 0 ), msg_int( msg, 1 ), (int)msg_int( msg, 2 ), L"",
                                                  frames, &args )))
        {
            event_invoke( &webview->process_failed, webview_sender( webview ), (IUnknown *)args );
            ICoreWebView2ProcessFailedEventArgs_Release( args );
        }
        if (frames) ICoreWebView2FrameInfoCollection_Release( frames );
        break;
    }
    case WV2_STATUS_BAR_TEXT:
        replace_string( &webview->status_bar_text, msg_wstr( msg, 0 ) );
        event_invoke( &webview->status_bar_text_changed, webview_sender( webview ), NULL );
        break;
    case WV2_AUDIO_STATE:
        if (webview->playing_audio != !!msg_int( msg, 0 ))
        {
            webview->playing_audio = !!msg_int( msg, 0 );
            event_invoke( &webview->is_document_playing_audio_changed, webview_sender( webview ), NULL );
        }
        break;
    case WV2_FAVICON_URI:
        replace_string( &webview->favicon_uri, msg_wstr( msg, 0 ) );
        event_invoke( &webview->favicon_changed, webview_sender( webview ), NULL );
        break;
    default:
        FIXME( "unhandled message %u\n", msg->type );
        break;
    }
}

/* Close() and the final Release: the WebView lets go of the application's event handlers */
static void webview_clear_events( struct webview *webview )
{
    event_list_clear( &webview->navigation_starting );
    event_list_clear( &webview->content_loading );
    event_list_clear( &webview->source_changed );
    event_list_clear( &webview->history_changed );
    event_list_clear( &webview->navigation_completed );
    event_list_clear( &webview->dom_content_loaded );
    event_list_clear( &webview->web_message_received );
    event_list_clear( &webview->new_window_requested );
    event_list_clear( &webview->document_title_changed );
    event_list_clear( &webview->web_resource_requested );
    event_list_clear( &webview->process_failed );
    event_list_clear( &webview->frame_navigation_starting );
    event_list_clear( &webview->frame_navigation_completed );
    event_list_clear( &webview->script_dialog_opening );
    event_list_clear( &webview->permission_requested );
    event_list_clear( &webview->frame_created );
    event_list_clear( &webview->download_starting );
    event_list_clear( &webview->client_certificate_requested );
    event_list_clear( &webview->contains_fullscreen_element_changed );
    event_list_clear( &webview->window_close_requested );
    event_list_clear( &webview->web_resource_response_received );
    event_list_clear( &webview->is_muted_changed );
    event_list_clear( &webview->is_document_playing_audio_changed );
    event_list_clear( &webview->is_default_download_dialog_open_changed );
    event_list_clear( &webview->basic_authentication_requested );
    event_list_clear( &webview->context_menu_requested );
    event_list_clear( &webview->status_bar_text_changed );
    event_list_clear( &webview->server_certificate_error_detected );
    event_list_clear( &webview->favicon_changed );
    event_list_clear( &webview->launching_external_uri_scheme );
    event_list_clear( &webview->notification_received );
    event_list_clear( &webview->screen_capture_starting );
    event_list_clear( &webview->dedicated_worker_created );
    event_list_clear( &webview->save_as_ui_showing );
    event_list_clear( &webview->save_file_security_check_starting );
}

/* As in Edge, the scripts still running when the WebView is closed give null, from inside Close */
void webview_end_scripts( struct webview *webview )
{
    struct script_request *request;
    BOOL found;

    do
    {
        found = FALSE;
        LIST_FOR_EACH_ENTRY( request, &webview->script_requests, struct script_request, entry )
        {
            if (!request->execute || request->with_result) continue;
            found = TRUE;
            list_remove( &request->entry );
            CALL_APPLICATION( ICoreWebView2ExecuteScriptCompletedHandler_Invoke(
                    (ICoreWebView2ExecuteScriptCompletedHandler *)request->handler, S_OK, L"null" ) );
            IUnknown_Release( request->handler );
            free( request );
            break;   /* the handler may have changed the list */
        }
    } while (found);
}

/* Calls still waiting for the browser when the WebView is closed fail, rather than never complete */
void webview_fail_pending( struct webview *webview )
{
    struct script_request *request, *next_request;
    struct cdp_request *cdp, *next_cdp;
    struct capture_request *capture, *next_capture;
    struct content_request *content, *next_content;
    struct print_request *print, *next_print;
    struct favicon_request *favicon, *next_favicon;
    const HRESULT hr = HRESULT_FROM_WIN32( ERROR_INVALID_STATE );

    if (!webview) return;
    LIST_FOR_EACH_ENTRY_SAFE( request, next_request, &webview->script_requests, struct script_request, entry )
    {
        list_remove( &request->entry );
        if (request->execute && request->with_result)
            CALL_APPLICATION( ICoreWebView2ExecuteScriptWithResultCompletedHandler_Invoke(
                    (ICoreWebView2ExecuteScriptWithResultCompletedHandler *)request->handler, hr, NULL ) );
        else if (request->execute)
            CALL_APPLICATION( ICoreWebView2ExecuteScriptCompletedHandler_Invoke(
                    (ICoreWebView2ExecuteScriptCompletedHandler *)request->handler, hr, NULL ) );
        else
            CALL_APPLICATION( ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler_Invoke(
                    (ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler *)request->handler, hr, NULL ) );
        IUnknown_Release( request->handler );
        free( request );
    }
    LIST_FOR_EACH_ENTRY_SAFE( cdp, next_cdp, &webview->cdp_requests, struct cdp_request, entry )
    {
        list_remove( &cdp->entry );
        if (cdp->handler)
        {
            CALL_APPLICATION( ICoreWebView2CallDevToolsProtocolMethodCompletedHandler_Invoke(
                    (ICoreWebView2CallDevToolsProtocolMethodCompletedHandler *)cdp->handler, hr, NULL ) );
            IUnknown_Release( cdp->handler );
        }
        free( cdp );
    }
    LIST_FOR_EACH_ENTRY_SAFE( content, next_content, &webview->content_requests, struct content_request, entry )
    {
        list_remove( &content->entry );
        CALL_APPLICATION( ICoreWebView2WebResourceResponseViewGetContentCompletedHandler_Invoke(
                (ICoreWebView2WebResourceResponseViewGetContentCompletedHandler *)content->handler, hr, NULL ) );
        IUnknown_Release( content->handler );
        free( content );
    }
    LIST_FOR_EACH_ENTRY_SAFE( capture, next_capture, &webview->capture_requests, struct capture_request, entry )
    {
        list_remove( &capture->entry );
        CALL_APPLICATION( ICoreWebView2CapturePreviewCompletedHandler_Invoke(
                (ICoreWebView2CapturePreviewCompletedHandler *)capture->handler, hr ) );
        IStream_Release( capture->stream );
        IUnknown_Release( capture->handler );
        free( capture );
    }
    LIST_FOR_EACH_ENTRY_SAFE( print, next_print, &webview->print_requests, struct print_request, entry )
    {
        list_remove( &print->entry );
        if (print->kind == 0)
            CALL_APPLICATION( ICoreWebView2PrintToPdfCompletedHandler_Invoke(
                    (ICoreWebView2PrintToPdfCompletedHandler *)print->handler, hr, FALSE ) );
        else if (print->kind == 1)
            CALL_APPLICATION( ICoreWebView2PrintToPdfStreamCompletedHandler_Invoke(
                    (ICoreWebView2PrintToPdfStreamCompletedHandler *)print->handler, hr, NULL ) );
        else
            CALL_APPLICATION( ICoreWebView2PrintCompletedHandler_Invoke( (ICoreWebView2PrintCompletedHandler *)print->handler,
                    hr, COREWEBVIEW2_PRINT_STATUS_OTHER_ERROR ) );
        IUnknown_Release( print->handler );
        free( print );
    }
    LIST_FOR_EACH_ENTRY_SAFE( favicon, next_favicon, &webview->favicon_requests, struct favicon_request, entry )
    {
        list_remove( &favicon->entry );
        CALL_APPLICATION( ICoreWebView2GetFaviconCompletedHandler_Invoke(
                (ICoreWebView2GetFaviconCompletedHandler *)favicon->handler, hr, NULL ) );
        IUnknown_Release( favicon->handler );
        free( favicon );
    }
}

/* The controller goes; the application may keep the WebView */
void webview_detach_controller( struct webview *webview )
{
    if (webview) webview->controller = NULL;
}

static void webview_drop_helpers( struct webview *webview )
{
    struct host_object_helper *helper;
    UINT i;

    for (i = 0; i < ARRAY_SIZE(webview->helpers); i++)
    {
        helper = webview->helpers[i];
        webview->helpers[i] = NULL;
        if (helper) helper->lpVtbl->Release( helper );
    }
}

void webview_close( struct webview *webview )
{
    webview->closed = TRUE;
    webview_drop_helpers( webview );   /* one may hold the WebView */
    webview_drop_methods( webview );
    webview_clear_events( webview );
    save_as_destroy( webview->save_as );
    webview->save_as = NULL;
    notifications_destroy( webview->notifications );
    webview->notifications = NULL;
    workers_clear( &webview->workers );
}

/* Ctrl+S, the browser's Save As key */
void webview_save_as_key( struct webview *webview )
{
    if (webview->closed || !settings_accelerator_keys( webview->settings )) return;
    if (!webview->save_as) return;
    save_as_show( webview->save_as, NULL );
}

BOOL webview_browser_accelerators( struct webview *webview )
{
    return !webview->closed && settings_accelerator_keys( webview->settings );
}

/* ICoreWebView2_29 */

static struct webview *impl_from_partial( struct webview_partial *iface )
{
    return CONTAINING_RECORD( iface, struct webview, partial_iface );
}

static HRESULT STDMETHODCALLTYPE partial_QueryInterface( struct webview_partial *iface, REFIID iid, void **out )
{
    return ICoreWebView2_29_QueryInterface( &impl_from_partial( iface )->ICoreWebView2_19_iface, iid, out );
}

static ULONG STDMETHODCALLTYPE partial_AddRef( struct webview_partial *iface )
{
    return ICoreWebView2_29_AddRef( &impl_from_partial( iface )->ICoreWebView2_19_iface );
}

static ULONG STDMETHODCALLTYPE partial_Release( struct webview_partial *iface )
{
    return ICoreWebView2_29_Release( &impl_from_partial( iface )->ICoreWebView2_19_iface );
}

static HRESULT STDMETHODCALLTYPE partial_AddHostObjectHelper( struct webview_partial *iface, IUnknown *unknown )
{
    struct webview *webview = impl_from_partial( iface );
    struct host_object_helper *helper, *oldest;
    HRESULT hr;
    UINT i;

    if (webview->thread != GetCurrentThreadId()) return RPC_E_WRONG_THREAD;
    if (!unknown) return E_POINTER;
    if (webview->closed) return S_OK;
    if (FAILED(hr = IUnknown_QueryInterface( unknown, &IID_ICoreWebView2PrivateHostObjectHelper, (void **)&helper )))
        return hr;
    /* .NET gives another one each time it wraps the WebView; the last ones do */
    oldest = webview->helpers[ARRAY_SIZE(webview->helpers) - 1];
    for (i = ARRAY_SIZE(webview->helpers) - 1; i; i--) webview->helpers[i] = webview->helpers[i - 1];
    webview->helpers[0] = helper;
    TRACE( "%p helper %p\n", webview, helper );
    if (oldest) oldest->lpVtbl->Release( oldest );
    return S_OK;
}

static const struct webview_partial_vtbl partial_vtbl =
{
    partial_QueryInterface,
    partial_AddRef,
    partial_Release,
    partial_AddHostObjectHelper,
};

static struct running_method *impl_from_continuation( struct method_continuation *iface )
{
    return CONTAINING_RECORD( iface, struct running_method, iface );
}

static void method_post_ended( HWND window, UINT view )
{
    struct msg *msg;

    if (!(msg = calloc( 1, sizeof(*msg) ))) return;
    msg->type = WV2_LOADER_METHOD_ENDED;
    msg->view = view;
    if (!PostMessageW( window, WM_WV2_MESSAGE, 0, (LPARAM)msg )) free( msg );   /* it is closed */
}

static HRESULT STDMETHODCALLTYPE continuation_QueryInterface( struct method_continuation *iface, REFIID iid, void **out )
{
    struct running_method *method = impl_from_continuation( iface );

    *out = NULL;
    if (IsEqualIID( iid, &IID_IMarshal ))   /* it may be called on any thread */
        return method->marshaler ? IUnknown_QueryInterface( method->marshaler, iid, out ) : E_NOINTERFACE;
    if (!IsEqualIID( iid, &IID_IUnknown ) && !IsEqualIID( iid, &IID_IAgileObject ) &&
        !IsEqualIID( iid, &IID_ICoreWebView2PrivateHostObjectAsyncMethodContinuation )) return E_NOINTERFACE;
    *out = iface;
    iface->lpVtbl->AddRef( iface );
    return S_OK;
}

static ULONG STDMETHODCALLTYPE continuation_AddRef( struct method_continuation *iface )
{
    return InterlockedIncrement( &impl_from_continuation( iface )->ref );
}

static ULONG STDMETHODCALLTYPE continuation_Release( struct method_continuation *iface )
{
    struct running_method *method = impl_from_continuation( iface );
    HWND window = method->window;
    UINT view = method->view;
    BOOL called = InterlockedCompareExchange( &method->called, 0, 0 );
    ULONG ref = InterlockedDecrement( &method->ref );

    /* the WebView's reference is left, and nobody who could call: see methods_ended. The method itself may
     * be gone here already */
    if (ref == 1 && !called) method_post_ended( window, view );
    if (ref) return ref;
    VariantClear( &method->result );
    if (method->marshaler) IUnknown_Release( method->marshaler );
    free( method );
    return 0;
}

static HRESULT STDMETHODCALLTYPE continuation_Invoke( struct method_continuation *iface, HRESULT error, VARIANT *result )
{
    struct running_method *method = impl_from_continuation( iface );

    if (InterlockedExchange( &method->called, TRUE )) return S_OK;
    method->hr = error;
    if (result && FAILED(VariantCopyInd( &method->result, result ))) method->hr = E_FAIL;
    InterlockedExchange( &method->ended, TRUE );
    method_post_ended( method->window, method->view );
    return S_OK;
}

static const struct method_continuation_vtbl continuation_vtbl =
{
    continuation_QueryInterface,
    continuation_AddRef,
    continuation_Release,
    continuation_Invoke,
};

/* Tells a user why a page gets nothing: once for each method, by its name only */
static void method_not_awaited( const WCHAR *member )
{
    static WCHAR *said[64];
    static UINT count;
    BOOL say = FALSE;
    UINT i;

    message_lock();
    for (i = 0; i < count; i++) if (!wcscmp( said[i], member )) break;
    if (i == count && count < ARRAY_SIZE(said) && (said[count] = wcsdup( member )))
    {
        count++;
        say = TRUE;
    }
    message_unlock();
    if (say) MESSAGE( "webview2: a page gets null from the method %s: it returns a Task, and with the application's "
                      "WebView2 library that is not waited for\n", debugstr_w( member ) + 1 /* no L */ );
}

BOOL webview_await_method( struct webview *webview, IDispatch *object, const WCHAR *member, UINT count,
                           VARIANT *result, UINT req )
{
    struct host_object_helper2 *helper = NULL;
    struct running_method *method, *other;
    BOOL is_async = FALSE, waits = FALSE;
    HRESULT hr;
    VARIANT var;
    UINT i;

    if (!webview || webview->closed || !webview->controller) return FALSE;
    V_VT( &var ) = VT_DISPATCH;
    V_DISPATCH( &var ) = object;
    IDispatch_AddRef( object );
    /* one is enough: they are all of the same library */
    for (i = 0; i < ARRAY_SIZE(webview->helpers) && !helper; i++)
    {
        if (!webview->helpers[i] || FAILED(webview->helpers[i]->lpVtbl->QueryInterface( webview->helpers[i],
                &IID_ICoreWebView2PrivateHostObjectHelper2, (void **)&helper )))
        {
            helper = NULL;
            continue;
        }
        if (FAILED(helper->lpVtbl->IsAsyncMethod( helper, &var, member, count, &is_async ))) is_async = FALSE;
    }
    if (is_async && !environment_awaits_tasks( webview->env ))
    {
        method_not_awaited( member );
        is_async = FALSE;
    }
    if (!is_async || webview->closed || !webview->controller || !(method = calloc( 1, sizeof(*method) )))
    {
        if (helper) helper->lpVtbl->Release( helper );
        VariantClear( &var );
        return FALSE;
    }
    method->iface.lpVtbl = &continuation_vtbl;
    method->ref = 2;   /* one is the list's */
    method->window = controller_message_window( webview->controller );
    method->view = webview->view;
    method->req = req;
    CoCreateFreeThreadedMarshaler( (IUnknown *)&method->iface, &method->marshaler );
    list_add_tail( &webview->running_methods, &method->entry );
    /* it may end in here already */
    hr = helper->lpVtbl->SetAsyncMethodContinuation( helper, &var, member, count, result, &method->iface );
    TRACE( "%s goes on, request %u, %#lx\n", debugstr_w( member ), req, hr );
    helper->lpVtbl->Release( helper );
    VariantClear( &var );
    if (FAILED(hr) && !InterlockedExchange( &method->called, TRUE ))
    {
        /* the page gets what the method returned, unless Close has answered it in there */
        LIST_FOR_EACH_ENTRY( other, &webview->running_methods, struct running_method, entry )
            if (other == method) { waits = TRUE; break; }
        if (waits)
        {
            list_remove( &method->entry );
            method->iface.lpVtbl->Release( &method->iface );
        }
        method->iface.lpVtbl->Release( &method->iface );
        return !waits;
    }
    method->iface.lpVtbl->Release( &method->iface );
    return TRUE;
}

BOOL webview_is_method( struct webview *webview, IDispatch *object, const WCHAR *member )
{
    struct host_object_helper *helpers[ARRAY_SIZE(webview->helpers)];
    BOOL is_method = FALSE;
    VARIANT var;
    UINT i;

    if (!webview) return FALSE;
    /* a helper may add another */
    for (i = 0; i < ARRAY_SIZE(helpers); i++)
        if ((helpers[i] = webview->helpers[i])) helpers[i]->lpVtbl->AddRef( helpers[i] );
    /* a reference of its own: the helper may put another object in it */
    V_VT( &var ) = VT_DISPATCH;
    V_DISPATCH( &var ) = object;
    IDispatch_AddRef( object );
    for (i = 0; i < ARRAY_SIZE(helpers) && !is_method; i++)
        if (helpers[i] && FAILED(helpers[i]->lpVtbl->IsMethodMember( helpers[i], &var, member, &is_method )))
            is_method = FALSE;
    VariantClear( &var );
    for (i = 0; i < ARRAY_SIZE(helpers); i++) if (helpers[i]) helpers[i]->lpVtbl->Release( helpers[i] );
    return is_method;
}

static HRESULT STDMETHODCALLTYPE webview_QueryInterface( ICoreWebView2_29 *iface, REFIID iid, void **out )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );

    if (IsEqualIID( iid, &IID_IUnknown ) || IsEqualIID( iid, &IID_ICoreWebView2 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_2 ) || IsEqualIID( iid, &IID_ICoreWebView2_3 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_4 ) || IsEqualIID( iid, &IID_ICoreWebView2_5 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_6 ) || IsEqualIID( iid, &IID_ICoreWebView2_7 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_8 ) || IsEqualIID( iid, &IID_ICoreWebView2_9 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_10 ) || IsEqualIID( iid, &IID_ICoreWebView2_11 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_12 ) || IsEqualIID( iid, &IID_ICoreWebView2_13 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_14 ) || IsEqualIID( iid, &IID_ICoreWebView2_15 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_16 ) || IsEqualIID( iid, &IID_ICoreWebView2_17 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_18 ) || IsEqualIID( iid, &IID_ICoreWebView2_19 ) || IsEqualIID( iid, &IID_ICoreWebView2_20 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_21 ) || IsEqualIID( iid, &IID_ICoreWebView2_22 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_23 ) || IsEqualIID( iid, &IID_ICoreWebView2_24 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_25 ) || IsEqualIID( iid, &IID_ICoreWebView2_26 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_27 ) || IsEqualIID( iid, &IID_ICoreWebView2_28 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2_29 ))
    {
        *out = &webview->ICoreWebView2_19_iface;
        ICoreWebView2_29_AddRef( iface );
        return S_OK;
    }
    if (IsEqualIID( iid, &IID_ICoreWebView2PrivatePartial ))
    {
        *out = &webview->partial_iface;
        ICoreWebView2_29_AddRef( iface );
        return S_OK;
    }
    WARN( "%s not implemented\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE webview_AddRef( ICoreWebView2_29 *iface )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    ULONG ref = InterlockedIncrement( &webview->ref );
    TRACE( "%p increasing refcount to %lu\n", webview, ref );
    return ref;
}

static ULONG STDMETHODCALLTYPE webview_Release( ICoreWebView2_29 *iface )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    ULONG ref = InterlockedDecrement( &webview->ref );
    struct script_request *request, *next_request;
    struct cdp_request *cdp, *next_cdp;
    struct capture_request *capture, *next_capture;
    struct content_request *content, *next_content;
    struct print_request *print_req, *next_print;
    struct favicon_request *fav, *next_fav;
    struct devtools_receiver *receiver, *next_receiver;
    struct host_object *object, *next_object;
    struct resource_filter *filter, *next_filter;

    TRACE( "%p decreasing refcount to %lu\n", webview, ref );
    if (ref) return ref;
    LIST_FOR_EACH_ENTRY_SAFE( request, next_request, &webview->script_requests, struct script_request, entry )
    {
        IUnknown_Release( request->handler );
        free( request );
    }
    frames_clear( &webview->frames );
    webview_clear_menu_items( webview );
    download_operations_clear( &webview->downloads );
    while (!list_empty( &webview->download_files ))
        download_file_end( LIST_ENTRY( list_head( &webview->download_files ), struct download_file, entry ) );
    LIST_FOR_EACH_ENTRY_SAFE( cdp, next_cdp, &webview->cdp_requests, struct cdp_request, entry )
    {
        if (cdp->handler) IUnknown_Release( cdp->handler );
        free( cdp );
    }
    LIST_FOR_EACH_ENTRY_SAFE( content, next_content, &webview->content_requests, struct content_request, entry )
    {
        IUnknown_Release( content->handler );
        free( content );
    }
    LIST_FOR_EACH_ENTRY_SAFE( capture, next_capture, &webview->capture_requests, struct capture_request, entry )
    {
        IStream_Release( capture->stream );
        IUnknown_Release( capture->handler );
        free( capture );
    }
    LIST_FOR_EACH_ENTRY_SAFE( print_req, next_print, &webview->print_requests, struct print_request, entry )
    {
        IUnknown_Release( print_req->handler );
        free( print_req );
    }
    LIST_FOR_EACH_ENTRY_SAFE( fav, next_fav, &webview->favicon_requests, struct favicon_request, entry )
    {
        IUnknown_Release( fav->handler );
        free( fav );
    }
    LIST_FOR_EACH_ENTRY_SAFE( receiver, next_receiver, &webview->devtools_receivers, struct devtools_receiver, entry )
    {
        receiver->webview = NULL;
        list_remove( &receiver->entry );
    }
    LIST_FOR_EACH_ENTRY_SAFE( object, next_object, &webview->host_objects, struct host_object, entry )
        host_object_free( object );
    webview_drop_helpers( webview );
    webview_drop_methods( webview );
    LIST_FOR_EACH_ENTRY_SAFE( filter, next_filter, &webview->resource_filters, struct resource_filter, entry )
    {
        free( filter->uri );
        free( filter );
    }
    webview_clear_events( webview );
    save_as_destroy( webview->save_as );
    notifications_destroy( webview->notifications );
    workers_clear( &webview->workers );
    if (webview->profile) ICoreWebView2Profile_Release( webview->profile );
    if (webview->cookie_manager) ICoreWebView2CookieManager_Release( webview->cookie_manager );
    if (webview->settings)
    {
        settings_detach( webview->settings );
        ICoreWebView2Settings_Release( webview->settings );
    }
    if (webview->find) find_detach( webview->find );
    ICoreWebView2Environment_Release( webview->env );
    free( webview->profile_name );
    free( webview->source );
    free( webview->title );
    free( webview->status_bar_text );
    free( webview->favicon_uri );
    host_release( webview->host );
    free( webview );
    return 0;
}

static HRESULT STDMETHODCALLTYPE webview_get_Find( ICoreWebView2_29 *iface, ICoreWebView2Find **value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );

    if (!value) return E_POINTER;
    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!webview->find && !(webview->find = find_create( webview->host, webview->view ))) return E_OUTOFMEMORY;
    *value = find_iface( webview->find );
    ICoreWebView2Find_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_Settings( ICoreWebView2_29 *iface, ICoreWebView2Settings **value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    *value = webview->settings;
    ICoreWebView2Settings_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_Source( ICoreWebView2_29 *iface, LPWSTR *value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    *value = wcsdup_co( webview->source ? webview->source : L"about:blank" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE webview_Navigate( ICoreWebView2_29 *iface, LPCWSTR uri )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    WCHAR *address;
    HRESULT hr;

    TRACE( "iface %p, uri %s\n", iface, debugstr_w( uri ) );
    if (!uri || !(address = navigate_uri( uri ))) return E_INVALIDARG;
    hr = send_string( webview, WV2_NAVIGATE, 0, address );
    free( address );
    return hr;
}

static HRESULT STDMETHODCALLTYPE webview_NavigateToString( ICoreWebView2_29 *iface, LPCWSTR html )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    TRACE( "iface %p, %u characters\n", iface, html ? (UINT)wcslen( html ) : 0 );
    if (!html) return E_INVALIDARG;
    return send_string( webview, WV2_NAVIGATE_STRING, 0, html );
}

#define EVENT( name, list, handler_type ) \
static HRESULT STDMETHODCALLTYPE webview_add_##name( ICoreWebView2_29 *iface, handler_type *handler, \
                                                     EventRegistrationToken *token ) \
{ \
    struct webview *webview = impl_from_ICoreWebView2_19( iface ); \
    return event_add( &webview->list, (IUnknown *)handler, token ); \
} \
static HRESULT STDMETHODCALLTYPE webview_remove_##name( ICoreWebView2_29 *iface, EventRegistrationToken token ) \
{ \
    struct webview *webview = impl_from_ICoreWebView2_19( iface ); \
    return event_remove( &webview->list, token ); \
}

EVENT( NavigationStarting, navigation_starting, ICoreWebView2NavigationStartingEventHandler )
EVENT( ContentLoading, content_loading, ICoreWebView2ContentLoadingEventHandler )
EVENT( SourceChanged, source_changed, ICoreWebView2SourceChangedEventHandler )
EVENT( HistoryChanged, history_changed, ICoreWebView2HistoryChangedEventHandler )
EVENT( NavigationCompleted, navigation_completed, ICoreWebView2NavigationCompletedEventHandler )
EVENT( WebMessageReceived, web_message_received, ICoreWebView2WebMessageReceivedEventHandler )
EVENT( DocumentTitleChanged, document_title_changed, ICoreWebView2DocumentTitleChangedEventHandler )
EVENT( WebResourceRequested, web_resource_requested, ICoreWebView2WebResourceRequestedEventHandler )
EVENT( DOMContentLoaded, dom_content_loaded, ICoreWebView2DOMContentLoadedEventHandler )
EVENT( FrameNavigationStarting, frame_navigation_starting, ICoreWebView2NavigationStartingEventHandler )
EVENT( FrameNavigationCompleted, frame_navigation_completed, ICoreWebView2NavigationCompletedEventHandler )
EVENT( FrameCreated, frame_created, ICoreWebView2FrameCreatedEventHandler )
EVENT( ContainsFullScreenElementChanged, contains_fullscreen_element_changed, ICoreWebView2ContainsFullScreenElementChangedEventHandler )
EVENT( WindowCloseRequested, window_close_requested, ICoreWebView2WindowCloseRequestedEventHandler )
EVENT( IsMutedChanged, is_muted_changed, ICoreWebView2IsMutedChangedEventHandler )
EVENT( IsDocumentPlayingAudioChanged, is_document_playing_audio_changed, ICoreWebView2IsDocumentPlayingAudioChangedEventHandler )
EVENT( IsDefaultDownloadDialogOpenChanged, is_default_download_dialog_open_changed, ICoreWebView2IsDefaultDownloadDialogOpenChangedEventHandler )
EVENT( StatusBarTextChanged, status_bar_text_changed, ICoreWebView2StatusBarTextChangedEventHandler )
EVENT( FaviconChanged, favicon_changed, ICoreWebView2FaviconChangedEventHandler )
EVENT( SaveAsUIShowing, save_as_ui_showing, ICoreWebView2SaveAsUIShowingEventHandler )
EVENT( NotificationReceived, notification_received, ICoreWebView2NotificationReceivedEventHandler )
EVENT( SaveFileSecurityCheckStarting, save_file_security_check_starting,
       ICoreWebView2SaveFileSecurityCheckStartingEventHandler )

static HRESULT STDMETHODCALLTYPE webview_ShowSaveAsUI( ICoreWebView2_29 *iface,
        ICoreWebView2ShowSaveAsUICompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    TRACE( "iface %p, handler %p\n", iface, handler );
    if (webview->closed || !webview->save_as) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    return save_as_show( webview->save_as, handler );
}

#define FLAG_EVENT( name, list, handler_type ) \
static HRESULT STDMETHODCALLTYPE webview_add_##name( ICoreWebView2_29 *iface, handler_type *handler, \
                                                     EventRegistrationToken *token ) \
{ \
    struct webview *webview = impl_from_ICoreWebView2_19( iface ); \
    HRESULT hr = event_add( &webview->list, (IUnknown *)handler, token ); \
    if (SUCCEEDED(hr)) webview_send_event_flags( webview ); \
    return hr; \
} \
static HRESULT STDMETHODCALLTYPE webview_remove_##name( ICoreWebView2_29 *iface, EventRegistrationToken token ) \
{ \
    struct webview *webview = impl_from_ICoreWebView2_19( iface ); \
    HRESULT hr = event_remove( &webview->list, token ); \
    webview_send_event_flags( webview ); \
    return hr; \
}

FLAG_EVENT( ProcessFailed, process_failed, ICoreWebView2ProcessFailedEventHandler )
FLAG_EVENT( ScriptDialogOpening, script_dialog_opening, ICoreWebView2ScriptDialogOpeningEventHandler )
FLAG_EVENT( NewWindowRequested, new_window_requested, ICoreWebView2NewWindowRequestedEventHandler )
FLAG_EVENT( PermissionRequested, permission_requested, ICoreWebView2PermissionRequestedEventHandler )
FLAG_EVENT( DownloadStarting, download_starting, ICoreWebView2DownloadStartingEventHandler )
FLAG_EVENT( ContextMenuRequested, context_menu_requested, ICoreWebView2ContextMenuRequestedEventHandler )
FLAG_EVENT( ScreenCaptureStarting, screen_capture_starting, ICoreWebView2ScreenCaptureStartingEventHandler )
FLAG_EVENT( DedicatedWorkerCreated, dedicated_worker_created, ICoreWebView2DedicatedWorkerCreatedEventHandler )
FLAG_EVENT( BasicAuthenticationRequested, basic_authentication_requested, ICoreWebView2BasicAuthenticationRequestedEventHandler )
FLAG_EVENT( WebResourceResponseReceived, web_resource_response_received, ICoreWebView2WebResourceResponseReceivedEventHandler )
FLAG_EVENT( ClientCertificateRequested, client_certificate_requested, ICoreWebView2ClientCertificateRequestedEventHandler )
FLAG_EVENT( ServerCertificateErrorDetected, server_certificate_error_detected, ICoreWebView2ServerCertificateErrorDetectedEventHandler )
FLAG_EVENT( LaunchingExternalUriScheme, launching_external_uri_scheme, ICoreWebView2LaunchingExternalUriSchemeEventHandler )

static HRESULT add_script_request_in_frame( struct webview *webview, UINT type, UINT32 frame_id,
                                            const WCHAR *script, IUnknown *handler, BOOL execute, BOOL with_result )
{
    struct script_request *request;
    struct msg_writer w;
    HRESULT hr;

    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!(request = malloc( sizeof(*request) ))) return E_OUTOFMEMORY;
    request->req = host_new_request( webview->host );
    request->frame_id = frame_id;
    request->handler = handler;
    request->execute = execute;
    request->with_result = with_result;
    if (handler) IUnknown_AddRef( handler );
    msg_start( &w, type, webview->view, request->req );
    msg_add_wstr( &w, script );
    msg_add_int( &w, frame_id );
    if (FAILED(hr = host_send( webview->host, &w )))
    {
        if (handler) IUnknown_Release( handler );
        free( request );
        return hr;
    }
    if (handler) list_add_tail( &webview->script_requests, &request->entry );
    else free( request );
    return S_OK;
}

static HRESULT add_script_request( struct webview *webview, UINT type, const WCHAR *script, IUnknown *handler,
                                   BOOL execute, BOOL with_result )
{
    return add_script_request_in_frame( webview, type, 0, script, handler, execute, with_result );
}

static HRESULT send_frame_message( struct webview *webview, UINT type, UINT32 frame_id, const WCHAR *str )
{
    struct msg_writer w;
    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!settings_web_messages( webview->settings )) return E_ACCESSDENIED;
    msg_start( &w, type, webview->view, 0 );
    msg_add_wstr( &w, str );
    msg_add_int( &w, frame_id );
    return host_send( webview->host, &w );
}

static HRESULT STDMETHODCALLTYPE webview_AddScriptToExecuteOnDocumentCreated( ICoreWebView2_29 *iface,
        LPCWSTR script, ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    TRACE( "iface %p, script %s\n", iface, debugstr_w( script ) );
    if (!script) return E_INVALIDARG;
    return add_script_request( webview, WV2_ADD_DOCUMENT_SCRIPT, script, (IUnknown *)handler, FALSE, FALSE );
}

static HRESULT STDMETHODCALLTYPE webview_RemoveScriptToExecuteOnDocumentCreated( ICoreWebView2_29 *iface, LPCWSTR id )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!id) return E_INVALIDARG;
    return send_string( webview, WV2_REMOVE_DOCUMENT_SCRIPT, 0, id );
}

static HRESULT STDMETHODCALLTYPE webview_ExecuteScript( ICoreWebView2_29 *iface, LPCWSTR script,
        ICoreWebView2ExecuteScriptCompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    TRACE( "iface %p, script %s\n", iface, debugstr_w( script ) );
    if (!script) return E_INVALIDARG;
    return add_script_request( webview, WV2_EXECUTE_SCRIPT, script, (IUnknown *)handler, TRUE, FALSE );
}

static HRESULT STDMETHODCALLTYPE webview_ExecuteScriptWithResult( ICoreWebView2_29 *iface, LPCWSTR script,
        ICoreWebView2ExecuteScriptWithResultCompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    TRACE( "iface %p, script %s\n", iface, debugstr_w( script ) );
    if (!script || !handler) return !script ? E_INVALIDARG : E_POINTER;
    return add_script_request( webview, WV2_EXECUTE_SCRIPT, script, (IUnknown *)handler, TRUE, TRUE );
}

static HRESULT STDMETHODCALLTYPE webview_Reload( ICoreWebView2_29 *iface )
{
    return send_simple( impl_from_ICoreWebView2_19( iface ), WV2_RELOAD );
}

static HRESULT STDMETHODCALLTYPE webview_PostWebMessageAsJson( ICoreWebView2_29 *iface, LPCWSTR json )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!json_valid_w( json )) return E_INVALIDARG;   /* the page runs it */
    return send_frame_message( webview, WV2_POST_MESSAGE, 0, json );
}

static HRESULT STDMETHODCALLTYPE webview_PostWebMessageAsJsonWithAdditionalObjects( ICoreWebView2_29 *iface,
        LPCWSTR json, ICoreWebView2ObjectCollectionView *objects )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct msg_writer w;
    HRESULT hr;

    TRACE( "iface %p, json %s, objects %p\n", iface, debugstr_w( json ), objects );
    if (!json_valid_w( json )) return E_INVALIDARG;
    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!settings_web_messages( webview->settings )) return E_ACCESSDENIED;
    msg_start( &w, WV2_POST_MESSAGE_OBJECTS, webview->view, 0 );
    msg_add_wstr( &w, json );
    msg_add_int( &w, 0 );   /* main frame */
    if (FAILED(hr = fs_handles_write( &w, objects )))
    {
        free( w.buf );
        return hr;
    }
    return host_send( webview->host, &w );
}

WCHAR *quote_wstr_json( const WCHAR *str )
{
    WCHAR *json, *p;
    const WCHAR *s;

    if (!(json = malloc( (wcslen( str ) * 6 + 3) * sizeof(WCHAR) ))) return NULL;
    p = json;
    *p++ = '"';
    for (s = str; *s; s++)
    {
        if (*s == '"' || *s == '\\') { *p++ = '\\'; *p++ = *s; }
        else if (*s < 0x20) p += swprintf( p, 7, L"\\u%04x", *s );
        else *p++ = *s;
    }
    *p++ = '"';
    *p = 0;
    return json;
}

static HRESULT STDMETHODCALLTYPE webview_PostWebMessageAsString( ICoreWebView2_29 *iface, LPCWSTR str )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    WCHAR *json;
    HRESULT hr;

    if (!str) return E_INVALIDARG;
    if (!(json = quote_wstr_json( str ))) return E_OUTOFMEMORY;
    hr = send_frame_message( webview, WV2_POST_MESSAGE, 0, json );
    free( json );
    return hr;
}

HRESULT webview_frame_execute_script( struct webview *webview, UINT32 frame_id, const WCHAR *script,
                                      ICoreWebView2ExecuteScriptCompletedHandler *handler )
{
    if (!webview || webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!script) return E_INVALIDARG;
    if (!handler) return E_POINTER;
    return add_script_request_in_frame( webview, WV2_EXECUTE_SCRIPT, frame_id, script, (IUnknown *)handler,
                                        TRUE, FALSE );
}

HRESULT webview_frame_post_message( struct webview *webview, UINT32 frame_id, const WCHAR *json )
{
    if (!webview || webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!json) return E_INVALIDARG;
    return send_frame_message( webview, WV2_POST_MESSAGE, frame_id, json );
}

HRESULT webview_frame_post_message_string( struct webview *webview, UINT32 frame_id, const WCHAR *str )
{
    WCHAR *json;
    HRESULT hr;

    if (!webview || webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!str) return E_INVALIDARG;
    if (!(json = quote_wstr_json( str ))) return E_OUTOFMEMORY;
    hr = send_frame_message( webview, WV2_POST_MESSAGE, frame_id, json );
    free( json );
    return hr;
}

HRESULT webview_frame_post_shared_buffer( struct webview *webview, UINT32 frame_id,
        ICoreWebView2SharedBuffer *buffer, COREWEBVIEW2_SHARED_BUFFER_ACCESS access, LPCWSTR additional_data )
{
    if (!webview || webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    return shared_buffer_post_to_script( webview->host, webview->view, frame_id, buffer, access, additional_data );
}

static HRESULT STDMETHODCALLTYPE webview_get_BrowserProcessId( ICoreWebView2_29 *iface, UINT32 *value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    *value = host_pid( webview->host );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_CanGoBack( ICoreWebView2_29 *iface, BOOL *value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    *value = webview->can_go_back;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_CanGoForward( ICoreWebView2_29 *iface, BOOL *value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    *value = webview->can_go_forward;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_GoBack( ICoreWebView2_29 *iface )
{
    return send_simple( impl_from_ICoreWebView2_19( iface ), WV2_GO_BACK );
}

static HRESULT STDMETHODCALLTYPE webview_GoForward( ICoreWebView2_29 *iface )
{
    return send_simple( impl_from_ICoreWebView2_19( iface ), WV2_GO_FORWARD );
}

static HRESULT STDMETHODCALLTYPE webview_Stop( ICoreWebView2_29 *iface )
{
    return send_simple( impl_from_ICoreWebView2_19( iface ), WV2_STOP );
}

static HRESULT STDMETHODCALLTYPE webview_get_DocumentTitle( ICoreWebView2_29 *iface, LPWSTR *value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    *value = wcsdup_co( webview->title ? webview->title : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE webview_AddHostObjectToScript( ICoreWebView2_29 *iface, LPCWSTR name,
        VARIANT *object )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct host_object *entry, *existing = NULL;
    HRESULT hr;

    TRACE( "iface %p, name %s, object %s\n", iface, debugstr_w( name ), object ? debugstr_variant( object ) : "(null)" );
    if (!name || !object) return E_INVALIDARG;
    LIST_FOR_EACH_ENTRY( entry, &webview->host_objects, struct host_object, entry )
        if (!wcscmp( entry->name, name )) existing = entry;
    if (!existing)
    {
        if (!(existing = calloc( 1, sizeof(*existing) )) || !(existing->name = wcsdup( name )))
        {
            free( existing );
            return E_OUTOFMEMORY;
        }
        VariantInit( &existing->object );
        list_add_tail( &webview->host_objects, &existing->entry );
    }
    VariantClear( &existing->object );
    if (FAILED(hr = VariantCopy( &existing->object, object ))) return hr;
    send_host_objects( webview );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_RemoveHostObjectFromScript( ICoreWebView2_29 *iface, LPCWSTR name )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct host_object *entry;

    if (!name) return E_INVALIDARG;
    LIST_FOR_EACH_ENTRY( entry, &webview->host_objects, struct host_object, entry )
    {
        if (wcscmp( entry->name, name )) continue;
        list_remove( &entry->entry );
        VariantClear( &entry->object );
        free( entry->name );
        free( entry );
        send_host_objects( webview );
        break;
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_OpenDevToolsWindow( ICoreWebView2_29 *iface )
{
    return send_simple( impl_from_ICoreWebView2_19( iface ), WV2_OPEN_DEVTOOLS );
}

static HRESULT STDMETHODCALLTYPE webview_get_ContainsFullScreenElement( ICoreWebView2_29 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = FALSE;
    return S_OK;
}

static HRESULT add_resource_filter( ICoreWebView2_29 *iface, LPCWSTR uri, COREWEBVIEW2_WEB_RESOURCE_CONTEXT context,
        COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS kinds )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct resource_filter *filter;
    char *pattern;

    TRACE( "iface %p, uri %s, context %d\n", iface, debugstr_w( uri ), context );
    if (!uri) return E_INVALIDARG;
    if (!(filter = malloc( sizeof(*filter) )) || !(filter->uri = wcsdup( uri )))
    {
        free( filter );
        return E_OUTOFMEMORY;
    }
    filter->context = context;
    filter->kinds = kinds;
    list_add_tail( &webview->resource_filters, &filter->entry );
    if ((pattern = wstr_to_utf8( uri )))
    {
        struct msg_writer w;
        msg_start( &w, WV2_ADD_RESOURCE_FILTER, webview->view, 0 );
        msg_add_str( &w, pattern );
        msg_add_int( &w, context );
        msg_add_int( &w, kinds );
        host_send( webview->host, &w );
        free( pattern );
    }
    return S_OK;
}

static HRESULT remove_resource_filter( ICoreWebView2_29 *iface, LPCWSTR uri, COREWEBVIEW2_WEB_RESOURCE_CONTEXT context,
        COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS kinds )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct resource_filter *filter;

    if (!uri) return E_INVALIDARG;
    LIST_FOR_EACH_ENTRY( filter, &webview->resource_filters, struct resource_filter, entry )
    {
        if (wcscmp( filter->uri, uri ) || filter->context != context || filter->kinds != kinds) continue;
        list_remove( &filter->entry );
        free( filter->uri );
        free( filter );
        if (!webview->closed)
        {
            struct msg_writer w;
            msg_start( &w, WV2_REMOVE_RESOURCE_FILTER, webview->view, 0 );
            msg_add_wstr( &w, uri );
            msg_add_int( &w, context );
            msg_add_int( &w, kinds );
            host_send( webview->host, &w );
        }
        return S_OK;
    }
    return HRESULT_FROM_WIN32( ERROR_NOT_FOUND );
}

static HRESULT STDMETHODCALLTYPE webview_get_Environment( ICoreWebView2_29 *iface, ICoreWebView2Environment **value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    *value = webview->env;
    ICoreWebView2Environment_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_FrameId( ICoreWebView2_29 *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_AddWebResourceRequestedFilter( ICoreWebView2_29 *iface, LPCWSTR uri,
        COREWEBVIEW2_WEB_RESOURCE_CONTEXT context )
{
    return add_resource_filter( iface, uri, context, COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL );
}

static HRESULT STDMETHODCALLTYPE webview_RemoveWebResourceRequestedFilter( ICoreWebView2_29 *iface, LPCWSTR uri,
        COREWEBVIEW2_WEB_RESOURCE_CONTEXT context )
{
    return remove_resource_filter( iface, uri, context, COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL );
}

static HRESULT STDMETHODCALLTYPE webview_AddWebResourceRequestedFilterWithRequestSourceKinds(
        ICoreWebView2_29 *iface, const LPCWSTR uri, const COREWEBVIEW2_WEB_RESOURCE_CONTEXT context,
        const COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS kinds )
{
    if (!kinds) return E_INVALIDARG;
    return add_resource_filter( iface, uri, context, kinds );
}

static HRESULT STDMETHODCALLTYPE webview_RemoveWebResourceRequestedFilterWithRequestSourceKinds(
        ICoreWebView2_29 *iface, const LPCWSTR uri, const COREWEBVIEW2_WEB_RESOURCE_CONTEXT context,
        const COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS kinds )
{
    if (!kinds) return E_INVALIDARG;
    return remove_resource_filter( iface, uri, context, kinds );
}

static HRESULT STDMETHODCALLTYPE webview_TrySuspend( ICoreWebView2_29 *iface,
        ICoreWebView2TrySuspendCompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct msg_writer w;
    if (!handler) return E_POINTER;
    webview->is_suspended = TRUE;
    msg_start( &w, WV2_SET_HIDDEN, webview->view, 0 );
    msg_add_int( &w, 1 );
    host_send( webview->host, &w );
    ICoreWebView2TrySuspendCompletedHandler_AddRef( handler );
    CALL_APPLICATION( ICoreWebView2TrySuspendCompletedHandler_Invoke( handler, S_OK, TRUE ) );
    ICoreWebView2TrySuspendCompletedHandler_Release( handler );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_Resume( ICoreWebView2_29 *iface )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct msg_writer w;
    webview->is_suspended = FALSE;
    msg_start( &w, WV2_SET_HIDDEN, webview->view, 0 );
    msg_add_int( &w, webview->hidden );   /* still hidden while IsVisible is FALSE */
    return host_send( webview->host, &w );
}

/* IsVisible: a WebView that is not visible is hidden for its page too (visibilityState,
 * timers and rendering slowed down), as in WebView2 */
void webview_set_visible( struct webview *webview, BOOL visible )
{
    struct msg_writer w;

    if (!webview || webview->closed || webview->hidden == !visible) return;
    webview->hidden = !visible;
    msg_start( &w, WV2_SET_HIDDEN, webview->view, 0 );
    msg_add_int( &w, webview->hidden || webview->is_suspended );
    host_send( webview->host, &w );
}

static HRESULT STDMETHODCALLTYPE webview_get_IsSuspended( ICoreWebView2_29 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2_19( iface )->is_suspended;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_SetVirtualHostNameToFolderMapping( ICoreWebView2_29 *iface,
        LPCWSTR host_name, LPCWSTR folder_path, COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND access_kind )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct msg_writer w;
    char *unix_path;
    HRESULT hr;

    if (!host_name || !folder_path) return E_INVALIDARG;
    unix_path = wine_get_unix_file_name( folder_path );
    if (!unix_path) return HRESULT_FROM_WIN32( ERROR_PATH_NOT_FOUND );
    msg_start( &w, WV2_SET_VIRTUAL_HOST, webview->view, 0 );
    msg_add_wstr( &w, host_name );
    msg_add_str( &w, unix_path );
    msg_add_int( &w, access_kind );
    hr = host_send( webview->host, &w );
    HeapFree( GetProcessHeap(), 0, unix_path );
    return hr;
}

static HRESULT STDMETHODCALLTYPE webview_ClearVirtualHostNameToFolderMapping( ICoreWebView2_29 *iface,
        LPCWSTR host_name )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!host_name) return E_INVALIDARG;
    return send_string( webview, WV2_CLEAR_VIRTUAL_HOST, 0, host_name );
}

static HRESULT STDMETHODCALLTYPE webview_get_IsMuted( ICoreWebView2_29 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2_19( iface )->is_muted;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_put_IsMuted( ICoreWebView2_29 *iface, BOOL value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct msg_writer w;
    value = !!value;
    if (webview->is_muted == value) return S_OK;
    webview->is_muted = value;
    msg_start( &w, WV2_SET_MUTED, webview->view, 0 );
    msg_add_int( &w, value );
    host_send( webview->host, &w );
    event_invoke( &webview->is_muted_changed, webview_sender( webview ), NULL );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_IsDocumentPlayingAudio( ICoreWebView2_29 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2_19( iface )->playing_audio;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_IsDefaultDownloadDialogOpen( ICoreWebView2_29 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2_19( iface )->download_dialog_open;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_OpenDefaultDownloadDialog( ICoreWebView2_29 *iface )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!webview->download_dialog_open)
    {
        webview->download_dialog_open = TRUE;
        event_invoke( &webview->is_default_download_dialog_open_changed, webview_sender( webview ), NULL );
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_CloseDefaultDownloadDialog( ICoreWebView2_29 *iface )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (webview->download_dialog_open)
    {
        webview->download_dialog_open = FALSE;
        event_invoke( &webview->is_default_download_dialog_open_changed, webview_sender( webview ), NULL );
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_DefaultDownloadDialogCornerAlignment( ICoreWebView2_29 *iface,
        COREWEBVIEW2_DEFAULT_DOWNLOAD_DIALOG_CORNER_ALIGNMENT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2_19( iface )->dialog_corner;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_put_DefaultDownloadDialogCornerAlignment( ICoreWebView2_29 *iface,
        COREWEBVIEW2_DEFAULT_DOWNLOAD_DIALOG_CORNER_ALIGNMENT value )
{
    impl_from_ICoreWebView2_19( iface )->dialog_corner = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_DefaultDownloadDialogMargin( ICoreWebView2_29 *iface, POINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2_19( iface )->dialog_margin;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_put_DefaultDownloadDialogMargin( ICoreWebView2_29 *iface, POINT value )
{
    impl_from_ICoreWebView2_19( iface )->dialog_margin = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_StatusBarText( ICoreWebView2_29 *iface, LPWSTR *value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    *value = wcsdup_co( webview->status_bar_text ? webview->status_bar_text : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE webview_get_FaviconUri( ICoreWebView2_29 *iface, LPWSTR *value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    *value = wcsdup_co( webview->favicon_uri ? webview->favicon_uri : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE webview_get_MemoryUsageTargetLevel( ICoreWebView2_29 *iface,
        COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL *level )
{
    if (!level) return E_POINTER;
    *level = impl_from_ICoreWebView2_19( iface )->memory_level;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_put_MemoryUsageTargetLevel( ICoreWebView2_29 *iface,
        COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL level )
{
    impl_from_ICoreWebView2_19( iface )->memory_level = level;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_Profile( ICoreWebView2_29 *iface, ICoreWebView2Profile **value )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!value) return E_POINTER;
    if (!webview->profile)
    {
        LPWSTR folder = NULL, path = NULL;
        const WCHAR *profile_name = L"Default", *locale = L"";
        BOOL in_private = FALSE;
        size_t len;
        HRESULT hr;
        (void)locale;
        if (webview->profile_name) profile_name = webview->profile_name;
        in_private = webview->in_private;
        ICoreWebView2Environment7_get_UserDataFolder( (ICoreWebView2Environment7 *)webview->env, &folder );
        if (!in_private && folder)
        {
            const WCHAR *profiles = host_profile_folder( webview->host );
            len = wcslen( folder ) + wcslen( profiles ) + wcslen( profile_name ) + 3;
            if ((path = malloc( len * sizeof(WCHAR) )))
                swprintf( path, len, L"%ls\\%ls\\%ls", folder, profiles, profile_name );
        }
        if (folder) CoTaskMemFree( folder );
        hr = profile_create( webview->host, webview->view, profile_name, path ? path : L"", in_private,
                             &webview->profile );
        free( path );
        if (FAILED(hr)) return hr;
    }
    *value = webview->profile;
    ICoreWebView2Profile_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_get_CookieManager( ICoreWebView2_29 *iface,
        ICoreWebView2CookieManager **cookie_manager )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!cookie_manager) return E_POINTER;
    if (!webview->cookie_manager)
    {
        ICoreWebView2Profile *profile = NULL;
        HRESULT hr = webview_get_Profile( iface, &profile );
        if (SUCCEEDED(hr) && profile)
        {
            hr = ICoreWebView2Profile5_get_CookieManager( (ICoreWebView2Profile5 *)profile, &webview->cookie_manager );
            ICoreWebView2Profile_Release( profile );
            if (FAILED(hr)) return hr;
        }
        else return hr;
    }
    *cookie_manager = webview->cookie_manager;
    ICoreWebView2CookieManager_AddRef( *cookie_manager );
    return S_OK;
}

struct task_manager_params
{
    UINT32 pid;
};

static LRESULT CALLBACK task_manager_proc( HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam )
{
    switch (msg)
    {
    case WM_CREATE:
    {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lparam;
        struct task_manager_params *p = cs ? cs->lpCreateParams : NULL;
        WCHAR text[256];
        if (p) swprintf( text, ARRAY_SIZE(text), L"WebView2 browser process\nHost process ID: %u\nRenderer: CEF subprocesses", p->pid );
        else wcscpy( text, L"WebView2 browser process" );
        CreateWindowExW( 0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFT,
                         18, 16, 320, 90, hwnd, NULL, GetModuleHandleW( NULL ), NULL );
        if (p) free( p );
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage( 0 );
        return 0;
    }
    return DefWindowProcW( hwnd, msg, wparam, lparam );
}

static DWORD WINAPI task_manager_thread( void *arg )
{
    struct task_manager_params *p = arg;
    WNDCLASSEXW wc = { sizeof(wc) };
    MSG msg;
    HWND hwnd;

    wc.lpfnWndProc = task_manager_proc;
    wc.hInstance = GetModuleHandleW( NULL );
    wc.hCursor = LoadCursorW( NULL, (const WCHAR *)IDC_ARROW );
    wc.lpszClassName = L"Wv2TaskManagerWnd";
    if (!RegisterClassExW( &wc ) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        free( p );
        return 0;
    }
    hwnd = CreateWindowExW( 0, wc.lpszClassName, L"WebView2 Task Manager",
                            WS_OVERLAPPEDWINDOW | WS_VISIBLE, 160, 140, 380, 170,
                            NULL, NULL, wc.hInstance, p );
    if (!hwnd)
    {
        free( p );
        return 0;
    }
    while (GetMessageW( &msg, NULL, 0, 0 ) > 0)
    {
        TranslateMessage( &msg );
        DispatchMessageW( &msg );
    }
    return 0;
}

static HRESULT STDMETHODCALLTYPE webview_OpenTaskManagerWindow( ICoreWebView2_29 *iface )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct task_manager_params *p;
    HANDLE thread;

    if (!(p = calloc( 1, sizeof(*p) ))) return E_OUTOFMEMORY;
    p->pid = host_pid( webview->host );
    if (!(thread = CreateThread( NULL, 0, task_manager_thread, p, 0, NULL )))
    {
        free( p );
        return HRESULT_FROM_WIN32( GetLastError() );
    }
    CloseHandle( thread );
    return S_OK;
}

static HRESULT send_print_request( struct webview *webview, UINT req, const char *unix_path,
                                   ICoreWebView2PrintSettings *settings, BOOL to_printer )
{
    struct msg_writer w;
    COREWEBVIEW2_PRINT_ORIENTATION orientation = COREWEBVIEW2_PRINT_ORIENTATION_PORTRAIT;
    double scale = 1.0, pw = 8.5, ph = 11.0;
    double mt = 0.0, mb = 0.0, ml = 0.0, mr = 0.0;
    BOOL backgrounds = FALSE, header_footer = FALSE;
    WCHAR *page_ranges = NULL, *printer = NULL;
    INT32 copies = 1;
    char buf[64];

    if (settings)
    {
        ICoreWebView2PrintSettings2 *settings2 = NULL;
        ICoreWebView2PrintSettings_get_Orientation( settings, &orientation );
        ICoreWebView2PrintSettings_get_ScaleFactor( settings, &scale );
        ICoreWebView2PrintSettings_get_PageWidth( settings, &pw );
        ICoreWebView2PrintSettings_get_PageHeight( settings, &ph );
        ICoreWebView2PrintSettings_get_MarginTop( settings, &mt );
        ICoreWebView2PrintSettings_get_MarginBottom( settings, &mb );
        ICoreWebView2PrintSettings_get_MarginLeft( settings, &ml );
        ICoreWebView2PrintSettings_get_MarginRight( settings, &mr );
        ICoreWebView2PrintSettings_get_ShouldPrintBackgrounds( settings, &backgrounds );
        ICoreWebView2PrintSettings_get_ShouldPrintHeaderAndFooter( settings, &header_footer );
        if (SUCCEEDED(ICoreWebView2PrintSettings_QueryInterface( settings, &IID_ICoreWebView2PrintSettings2,
                                                                 (void **)&settings2 )))
        {
            ICoreWebView2PrintSettings2_get_PageRanges( settings2, &page_ranges );
            ICoreWebView2PrintSettings2_get_PrinterName( settings2, &printer );
            ICoreWebView2PrintSettings2_get_Copies( settings2, &copies );
            ICoreWebView2PrintSettings2_Release( settings2 );
        }
    }

    msg_start( &w, WV2_PRINT_TO_PDF, webview->view, req );
    msg_add_str( &w, unix_path ? unix_path : "" );
    msg_add_int( &w, orientation == COREWEBVIEW2_PRINT_ORIENTATION_LANDSCAPE );
    msg_add_int( &w, backgrounds );
    sprintf( buf, "%.6f", scale ); msg_add_str( &w, buf );
    sprintf( buf, "%.6f", pw ); msg_add_str( &w, buf );
    sprintf( buf, "%.6f", ph ); msg_add_str( &w, buf );
    sprintf( buf, "%.6f", mt ); msg_add_str( &w, buf );
    sprintf( buf, "%.6f", mb ); msg_add_str( &w, buf );
    sprintf( buf, "%.6f", ml ); msg_add_str( &w, buf );
    sprintf( buf, "%.6f", mr ); msg_add_str( &w, buf );
    msg_add_int( &w, header_footer );
    msg_add_wstr( &w, page_ranges ? page_ranges : L"" );
    if (page_ranges) CoTaskMemFree( page_ranges );
    if (to_printer)
    {
        msg_add_int( &w, 1 );
        msg_add_wstr( &w, printer ? printer : L"" );
        msg_add_int( &w, copies > 0 ? copies : 1 );
    }
    if (printer) CoTaskMemFree( printer );
    return host_send( webview->host, &w );
}

static HRESULT STDMETHODCALLTYPE webview_CapturePreview( ICoreWebView2_29 *iface,
        COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT image_format, IStream *image_stream,
        ICoreWebView2CapturePreviewCompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct capture_request *request;
    UINT app_dpi, screen_dpi;
    struct msg_writer w;
    HRESULT hr;

    if (!handler) return E_POINTER;
    if (!image_stream) return E_INVALIDARG;
    if (image_format != COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG &&
        image_format != COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_JPEG) return E_INVALIDARG;
    if (!(request = calloc( 1, sizeof(*request) ))) return E_OUTOFMEMORY;
    request->req = host_new_request( webview->host );
    request->stream = image_stream;
    IStream_AddRef( image_stream );
    request->handler = (IUnknown *)handler;
    IUnknown_AddRef( request->handler );
    list_add_tail( &webview->capture_requests, &request->entry );
    app_dpi = screen_dpi = page_dpi();
    if (webview->controller) controller_pixel_dpi( webview->controller, &app_dpi, &screen_dpi );
    msg_start( &w, WV2_CAPTURE_PREVIEW, webview->view, request->req );
    msg_add_int( &w, image_format );
    msg_add_int( &w, app_dpi );
    msg_add_int( &w, screen_dpi );
    if (FAILED(hr = host_send( webview->host, &w )))
    {
        list_remove( &request->entry );
        IStream_Release( request->stream );
        IUnknown_Release( request->handler );
        free( request );
    }
    return hr;
}

static HRESULT call_cdp( struct webview *webview, LPCWSTR session, LPCWSTR method_name, LPCWSTR parameters,
                          ICoreWebView2CallDevToolsProtocolMethodCompletedHandler *handler )
{
    struct cdp_request *request;
    struct msg_writer w;
    HRESULT hr;

    if (!method_name) return E_INVALIDARG;
    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!(request = calloc( 1, sizeof(*request) ))) return E_OUTOFMEMORY;
    request->req = host_new_request( webview->host );
    if ((request->handler = (IUnknown *)handler)) IUnknown_AddRef( request->handler );   /* optional */
    list_add_tail( &webview->cdp_requests, &request->entry );
    msg_start( &w, WV2_CDP_CALL, webview->view, request->req );
    msg_add_wstr( &w, method_name );
    msg_add_wstr( &w, parameters ? parameters : L"{}" );
    msg_add_wstr( &w, session ? session : L"" );
    if (FAILED(hr = host_send( webview->host, &w )))
    {
        list_remove( &request->entry );
        if (request->handler) IUnknown_Release( request->handler );
        free( request );
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE webview_CallDevToolsProtocolMethod( ICoreWebView2_29 *iface,
        LPCWSTR method_name, LPCWSTR parameters_as_json,
        ICoreWebView2CallDevToolsProtocolMethodCompletedHandler *handler )
{
    return call_cdp( impl_from_ICoreWebView2_19( iface ), NULL, method_name, parameters_as_json, handler );
}

static HRESULT STDMETHODCALLTYPE webview_CallDevToolsProtocolMethodForSession( ICoreWebView2_29 *iface,
        LPCWSTR session_id, LPCWSTR method_name, LPCWSTR parameters_as_json,
        ICoreWebView2CallDevToolsProtocolMethodCompletedHandler *handler )
{
    return call_cdp( impl_from_ICoreWebView2_19( iface ), session_id, method_name, parameters_as_json, handler );
}

static inline struct devtools_receiver *impl_from_ICoreWebView2DevToolsProtocolEventReceiver(
        ICoreWebView2DevToolsProtocolEventReceiver *iface )
{
    return CONTAINING_RECORD( iface, struct devtools_receiver, iface );
}

IMPLEMENT_UNKNOWN( devtools_receiver, ICoreWebView2DevToolsProtocolEventReceiver,
{
    if (object->webview)
    {
        list_remove( &object->entry );
        object->webview = NULL;
    }
    free( object->event_name );
    event_list_clear( &object->handlers );
}, &IID_ICoreWebView2DevToolsProtocolEventReceiver )

static HRESULT STDMETHODCALLTYPE devtools_receiver_add_DevToolsProtocolEventReceived(
        ICoreWebView2DevToolsProtocolEventReceiver *iface,
        ICoreWebView2DevToolsProtocolEventReceivedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2DevToolsProtocolEventReceiver( iface )->handlers,
                      (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE devtools_receiver_remove_DevToolsProtocolEventReceived(
        ICoreWebView2DevToolsProtocolEventReceiver *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2DevToolsProtocolEventReceiver( iface )->handlers, token );
}

#include "extra_devtools_receiver_vtbl.h"

static HRESULT STDMETHODCALLTYPE webview_GetDevToolsProtocolEventReceiver( ICoreWebView2_29 *iface,
        LPCWSTR event_name, ICoreWebView2DevToolsProtocolEventReceiver **receiver )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct devtools_receiver *r;

    if (!event_name || !receiver) return !receiver ? E_POINTER : E_INVALIDARG;
    if (!(r = calloc( 1, sizeof(*r) ))) return E_OUTOFMEMORY;
    r->iface.lpVtbl = &devtools_receiver_vtbl;
    r->ref = 1;
    r->webview = webview;
    r->event_name = wcsdup( event_name );
    if (!r->event_name) { free( r ); return E_OUTOFMEMORY; }
    event_list_init( &r->handlers );
    list_add_tail( &webview->devtools_receivers, &r->entry );
    *receiver = &r->iface;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_NavigateWithWebResourceRequest( ICoreWebView2_29 *iface,
        ICoreWebView2WebResourceRequest *request_iface )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    WCHAR *uri = NULL, *method = NULL, *headers = NULL;
    IStream *content = NULL;
    char *body = NULL;
    size_t body_len = 0, body_cap = 0;
    struct msg_writer w;
    IErrorInfo *record;
    HRESULT hr;

    if (!request_iface) return E_INVALIDARG;
    if (FAILED(hr = web_resource_request_get_details( request_iface, &uri, &method, &headers, &content )))
        return hr;
    record = error_record_take();   /* the stream may be the application's */
    if (content)
    {
        LARGE_INTEGER zero = {0};
        IStream_Seek( content, zero, STREAM_SEEK_SET, NULL );
        for (;;)
        {
            ULONG got = 0;
            char chunk[8192];
            if (body_len + sizeof(chunk) > body_cap)
            {
                size_t new_cap = body_cap ? body_cap * 2 : 16384;
                char *grown;
                while (new_cap < body_len + sizeof(chunk)) new_cap *= 2;
                if (!(grown = realloc( body, new_cap ))) { hr = E_OUTOFMEMORY; goto done; }
                body = grown; body_cap = new_cap;
            }
            if (FAILED(IStream_Read( content, chunk, sizeof(chunk), &got )) || !got) break;
            memcpy( body + body_len, chunk, got );
            body_len += got;
        }
        IStream_Release( content );
        content = NULL;
    }
    msg_start( &w, WV2_NAVIGATE_REQUEST, webview->view, 0 );
    msg_add_wstr( &w, uri ? uri : L"" );
    msg_add_wstr( &w, method && *method ? method : L"GET" );
    msg_add_wstr( &w, headers ? headers : L"" );
    if (body_len) msg_add( &w, body, body_len );
    else msg_add_str( &w, "" );
    hr = host_send( webview->host, &w );
done:
    error_record_put_back( record );
    free( uri ); free( method ); free( headers ); free( body );
    return hr;
}

static HRESULT STDMETHODCALLTYPE webview_PrintToPdf( ICoreWebView2_29 *iface, LPCWSTR result_file_path,
        ICoreWebView2PrintSettings *print_settings, ICoreWebView2PrintToPdfCompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct print_request *request;
    char *unix_path;
    HRESULT hr;

    if (!handler) return E_POINTER;
    if (!result_file_path) return E_INVALIDARG;
    if (!(unix_path = wine_get_unix_file_name( result_file_path ))) return HRESULT_FROM_WIN32( ERROR_PATH_NOT_FOUND );
    if (!(request = calloc( 1, sizeof(*request) )))
    {
        HeapFree( GetProcessHeap(), 0, unix_path );
        return E_OUTOFMEMORY;
    }
    request->req = host_new_request( webview->host );
    request->kind = 0;
    request->handler = (IUnknown *)handler;
    IUnknown_AddRef( request->handler );
    list_add_tail( &webview->print_requests, &request->entry );
    hr = send_print_request( webview, request->req, unix_path, print_settings, FALSE );
    HeapFree( GetProcessHeap(), 0, unix_path );
    if (FAILED(hr))
    {
        list_remove( &request->entry );
        IUnknown_Release( request->handler );
        free( request );
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE webview_PrintToPdfStream( ICoreWebView2_29 *iface,
        ICoreWebView2PrintSettings *print_settings, ICoreWebView2PrintToPdfStreamCompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct print_request *request;
    HRESULT hr;

    if (!handler) return E_POINTER;
    if (!(request = calloc( 1, sizeof(*request) ))) return E_OUTOFMEMORY;
    request->req = host_new_request( webview->host );
    request->kind = 1;
    request->handler = (IUnknown *)handler;
    IUnknown_AddRef( request->handler );
    list_add_tail( &webview->print_requests, &request->entry );
    hr = send_print_request( webview, request->req, "", print_settings, FALSE );
    if (FAILED(hr))
    {
        list_remove( &request->entry );
        IUnknown_Release( request->handler );
        free( request );
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE webview_Print( ICoreWebView2_29 *iface,
        ICoreWebView2PrintSettings *print_settings, ICoreWebView2PrintCompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct print_request *request;
    HRESULT hr;

    /* no dialog: the page goes to the printer of the settings, or the default one, and the
       handler gets the outcome */
    if (!handler) return E_POINTER;
    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!(request = calloc( 1, sizeof(*request) ))) return E_OUTOFMEMORY;
    request->req = host_new_request( webview->host );
    request->kind = 2;
    request->handler = (IUnknown *)handler;
    IUnknown_AddRef( request->handler );
    list_add_tail( &webview->print_requests, &request->entry );
    hr = send_print_request( webview, request->req, "", print_settings, TRUE );
    if (FAILED(hr))
    {
        list_remove( &request->entry );
        IUnknown_Release( request->handler );
        free( request );
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE webview_ShowPrintUI( ICoreWebView2_29 *iface,
        COREWEBVIEW2_PRINT_DIALOG_KIND print_dialog_kind )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct msg_writer w;
    msg_start( &w, WV2_PRINT_UI, webview->view, 0 );
    msg_add_int( &w, print_dialog_kind );
    return host_send( webview->host, &w );
}

static HRESULT STDMETHODCALLTYPE webview_ClearServerCertificateErrorActions( ICoreWebView2_29 *iface,
        ICoreWebView2ClearServerCertificateErrorActionsCompletedHandler *handler )
{
    (void)iface;
    if (!handler) return E_POINTER;
    ICoreWebView2ClearServerCertificateErrorActionsCompletedHandler_AddRef( handler );
    CALL_APPLICATION( ICoreWebView2ClearServerCertificateErrorActionsCompletedHandler_Invoke( handler, S_OK ) );
    ICoreWebView2ClearServerCertificateErrorActionsCompletedHandler_Release( handler );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE webview_GetFavicon( ICoreWebView2_29 *iface,
        COREWEBVIEW2_FAVICON_IMAGE_FORMAT format, ICoreWebView2GetFaviconCompletedHandler *handler )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    struct favicon_request *request;
    struct msg_writer w;
    HRESULT hr;

    if (!handler) return E_POINTER;
    if (!(request = calloc( 1, sizeof(*request) ))) return E_OUTOFMEMORY;
    request->req = host_new_request( webview->host );
    request->handler = (IUnknown *)handler;
    IUnknown_AddRef( request->handler );
    list_add_tail( &webview->favicon_requests, &request->entry );
    msg_start( &w, WV2_GET_FAVICON, webview->view, request->req );
    msg_add_int( &w, format );
    if (FAILED(hr = host_send( webview->host, &w )))
    {
        list_remove( &request->entry );
        IUnknown_Release( request->handler );
        free( request );
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE webview_PostSharedBufferToScript( ICoreWebView2_29 *iface,
        ICoreWebView2SharedBuffer *shared_buffer, COREWEBVIEW2_SHARED_BUFFER_ACCESS access,
        LPCWSTR additional_data_as_json )
{
    struct webview *webview = impl_from_ICoreWebView2_19( iface );
    if (!shared_buffer) return E_INVALIDARG;
    if (access != COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_ONLY &&
        access != COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_WRITE) return E_INVALIDARG;
    if (webview->closed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    return shared_buffer_post_to_script( webview->host, webview->view, 0, shared_buffer, access,
                                         additional_data_as_json );
}

/* As in WebView2, a WebView is used on the thread that created it */
static BOOL webview_wrong_thread( ICoreWebView2_29 *iface )
{
    return impl_from_ICoreWebView2_19( iface )->thread != GetCurrentThreadId();
}

#include "webview_vtbl.h"

void webview_update_event_flags( struct webview *webview )
{
    if (webview && !webview->closed) webview_send_event_flags( webview );
}

struct webview *webview_create( struct controller *controller, ICoreWebView2Environment *env, struct host *host,
                                UINT view )
{
    struct webview *webview;

    if (!(webview = calloc( 1, sizeof(*webview) ))) return NULL;
    webview->ICoreWebView2_19_iface.lpVtbl = &webview_vtbl;
    webview->partial_iface.lpVtbl = &partial_vtbl;
    webview->thread = GetCurrentThreadId();
    webview->ref = 1;
    webview->controller = controller;   /* cleared by webview_detach_controller */
    webview->env = env;
    ICoreWebView2Environment_AddRef( env );   /* the application may keep us longer than the controller */
    {
        const WCHAR *name, *locale;
        controller_get_profile_options( controller, &name, &locale, &webview->in_private );
        webview->profile_name = wcsdup( name );
    }
    webview->host = host;
    host_add_ref( host );
    webview->view = view;
    list_init( &webview->script_requests );
    list_init( &webview->frames );
    list_init( &webview->downloads );
    list_init( &webview->download_files );
    list_init( &webview->cdp_requests );
    list_init( &webview->capture_requests );
    list_init( &webview->content_requests );
    list_init( &webview->print_requests );
    list_init( &webview->favicon_requests );
    list_init( &webview->devtools_receivers );
    list_init( &webview->host_objects );
    list_init( &webview->running_methods );
    list_init( &webview->resource_filters );
    event_list_init( &webview->navigation_starting );
    event_list_init( &webview->content_loading );
    event_list_init( &webview->source_changed );
    event_list_init( &webview->history_changed );
    event_list_init( &webview->navigation_completed );
    event_list_init( &webview->dom_content_loaded );
    event_list_init( &webview->web_message_received );
    event_list_init( &webview->new_window_requested );
    event_list_init( &webview->document_title_changed );
    event_list_init( &webview->web_resource_requested );
    event_list_init( &webview->process_failed );
    event_list_init( &webview->frame_navigation_starting );
    event_list_init( &webview->frame_navigation_completed );
    event_list_init( &webview->script_dialog_opening );
    event_list_init( &webview->permission_requested );
    event_list_init( &webview->frame_created );
    event_list_init( &webview->download_starting );
    event_list_init( &webview->client_certificate_requested );
    event_list_init( &webview->contains_fullscreen_element_changed );
    event_list_init( &webview->window_close_requested );
    event_list_init( &webview->web_resource_response_received );
    event_list_init( &webview->is_muted_changed );
    event_list_init( &webview->is_document_playing_audio_changed );
    event_list_init( &webview->is_default_download_dialog_open_changed );
    event_list_init( &webview->basic_authentication_requested );
    event_list_init( &webview->context_menu_requested );
    event_list_init( &webview->status_bar_text_changed );
    event_list_init( &webview->server_certificate_error_detected );
    event_list_init( &webview->favicon_changed );
    event_list_init( &webview->launching_external_uri_scheme );
    event_list_init( &webview->save_as_ui_showing );
    event_list_init( &webview->save_file_security_check_starting );
    event_list_init( &webview->notification_received );
    event_list_init( &webview->screen_capture_starting );
    event_list_init( &webview->dedicated_worker_created );
    list_init( &webview->workers );
    webview->dialog_corner = COREWEBVIEW2_DEFAULT_DOWNLOAD_DIALOG_CORNER_ALIGNMENT_BOTTOM_RIGHT;
    webview->memory_level = COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL;
    if (FAILED(settings_create( webview, &webview->settings )))
    {
        host_release( host );
        free( webview );
        return NULL;
    }
    webview->save_as = save_as_create( host, view, controller, webview_sender( webview ),
                                       &webview->save_as_ui_showing, &webview->save_file_security_check_starting );
    webview->notifications = notifications_create( host, view );
    return webview;
}

/* Settings */

struct settings
{
    ICoreWebView2Settings9 ICoreWebView2Settings8_iface;
    LONG ref;
    struct webview *webview;    /* not held: it holds us */
    BOOL script, web_message, default_script_dialogs, status_bar, dev_tools, default_context_menus,
         host_objects, zoom_control, built_in_error_page, browser_accelerator_keys, password_autosave,
         general_autofill, pinch_zoom, swipe_navigation, reputation_checking, non_client_region;
    COREWEBVIEW2_PDF_TOOLBAR_ITEMS hidden_pdf_toolbar_items;
    WCHAR *user_agent;
};

static inline struct settings *impl_from_ICoreWebView2Settings8( ICoreWebView2Settings9 *iface )
{
    return CONTAINING_RECORD( iface, struct settings, ICoreWebView2Settings8_iface );
}

BOOL settings_web_messages( ICoreWebView2Settings *iface )
{
    return iface && impl_from_ICoreWebView2Settings8( (ICoreWebView2Settings9 *)iface )->web_message;
}

BOOL settings_flag( ICoreWebView2Settings *iface, enum setting_flag flag )
{
    struct settings *settings;

    if (!iface) return TRUE;
    settings = impl_from_ICoreWebView2Settings8( (ICoreWebView2Settings9 *)iface );
    switch (flag)
    {
    case SETTING_SCRIPT: return settings->script;
    case SETTING_HOST_OBJECTS: return settings->host_objects;
    case SETTING_DEFAULT_SCRIPT_DIALOGS: return settings->default_script_dialogs;
    case SETTING_STATUS_BAR: return settings->status_bar;
    case SETTING_DEV_TOOLS: return settings->dev_tools;
    case SETTING_ZOOM_CONTROL: return settings->zoom_control;
    case SETTING_ERROR_PAGE: return settings->built_in_error_page;
    case SETTING_PINCH_ZOOM: return settings->pinch_zoom;
    }
    return TRUE;
}

BOOL settings_context_menus( ICoreWebView2Settings *iface )
{
    return impl_from_ICoreWebView2Settings8( (ICoreWebView2Settings9 *)iface )->default_context_menus;
}

BOOL settings_accelerator_keys( ICoreWebView2Settings *iface )
{
    return impl_from_ICoreWebView2Settings8( (ICoreWebView2Settings9 *)iface )->browser_accelerator_keys;
}

static HRESULT STDMETHODCALLTYPE settings_QueryInterface( ICoreWebView2Settings9 *iface, REFIID iid, void **out )
{
    struct settings *settings = impl_from_ICoreWebView2Settings8( iface );

    if (IsEqualIID( iid, &IID_IUnknown ) || IsEqualIID( iid, &IID_ICoreWebView2Settings ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Settings2 ) || IsEqualIID( iid, &IID_ICoreWebView2Settings3 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Settings4 ) || IsEqualIID( iid, &IID_ICoreWebView2Settings5 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Settings6 ) || IsEqualIID( iid, &IID_ICoreWebView2Settings7 ) ||
        IsEqualIID( iid, &IID_ICoreWebView2Settings8 ) || IsEqualIID( iid, &IID_ICoreWebView2Settings9 ))
    {
        *out = &settings->ICoreWebView2Settings8_iface;
        ICoreWebView2Settings9_AddRef( iface );
        return S_OK;
    }
    WARN( "%s not implemented\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE settings_AddRef( ICoreWebView2Settings9 *iface )
{
    return InterlockedIncrement( &impl_from_ICoreWebView2Settings8( iface )->ref );
}

static ULONG STDMETHODCALLTYPE settings_Release( ICoreWebView2Settings9 *iface )
{
    struct settings *settings = impl_from_ICoreWebView2Settings8( iface );
    ULONG ref = InterlockedDecrement( &settings->ref );
    if (!ref)
    {
        free( settings->user_agent );
        free( settings );
    }
    return ref;
}

/* notify: a change goes to the browser process (the defaults are set in settings_create) */
#define BOOL_SETTING( name, field, notify ) \
static HRESULT STDMETHODCALLTYPE settings_get_##name( ICoreWebView2Settings9 *iface, BOOL *value ) \
{ \
    if (!value) return E_POINTER; \
    *value = impl_from_ICoreWebView2Settings8( iface )->field; \
    return S_OK; \
} \
static HRESULT STDMETHODCALLTYPE settings_put_##name( ICoreWebView2Settings9 *iface, BOOL value ) \
{ \
    struct settings *settings = impl_from_ICoreWebView2Settings8( iface ); \
    TRACE( "iface %p, " #name " %d\n", iface, value ); \
    settings->field = !!value; \
    if (notify && settings->webview) webview_settings_changed( settings->webview ); \
    return S_OK; \
}

BOOL_SETTING( IsScriptEnabled, script, TRUE )
BOOL_SETTING( IsWebMessageEnabled, web_message, TRUE )
BOOL_SETTING( AreDefaultScriptDialogsEnabled, default_script_dialogs, TRUE )
BOOL_SETTING( IsStatusBarEnabled, status_bar, TRUE )
BOOL_SETTING( AreDevToolsEnabled, dev_tools, TRUE )
BOOL_SETTING( AreDefaultContextMenusEnabled, default_context_menus, TRUE )
BOOL_SETTING( AreHostObjectsAllowed, host_objects, TRUE )
BOOL_SETTING( IsZoomControlEnabled, zoom_control, TRUE )
BOOL_SETTING( IsBuiltInErrorPageEnabled, built_in_error_page, TRUE )
BOOL_SETTING( AreBrowserAcceleratorKeysEnabled, browser_accelerator_keys, TRUE )
BOOL_SETTING( IsPasswordAutosaveEnabled, password_autosave, FALSE )
BOOL_SETTING( IsGeneralAutofillEnabled, general_autofill, FALSE )
BOOL_SETTING( IsPinchZoomEnabled, pinch_zoom, TRUE )
BOOL_SETTING( IsSwipeNavigationEnabled, swipe_navigation, FALSE )
BOOL_SETTING( IsReputationCheckingRequired, reputation_checking, FALSE )
BOOL_SETTING( IsNonClientRegionSupportEnabled, non_client_region, FALSE )

static HRESULT STDMETHODCALLTYPE settings_get_UserAgent( ICoreWebView2Settings9 *iface, LPWSTR *value )
{
    struct settings *settings = impl_from_ICoreWebView2Settings8( iface );
    WCHAR major[16] = L"156", buf[256];
    const WCHAR *version;
    unsigned int i;

    if (!value) return E_POINTER;
    if (settings->user_agent && *settings->user_agent)
    {
        *value = wcsdup_co( settings->user_agent );
        return *value ? S_OK : E_OUTOFMEMORY;
    }
    /* Edge's own user agent until the application sets one, which applications often extend */
    if (settings->webview && (version = host_browser_version( settings->webview->host )) && *version)
    {
        for (i = 0; i < ARRAY_SIZE(major) - 1 && version[i] >= '0' && version[i] <= '9'; i++) major[i] = version[i];
        if (i) major[i] = 0;
    }
    swprintf( buf, ARRAY_SIZE(buf), L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) "
              L"Chrome/%s.0.0.0 Safari/537.36 Edg/%s.0.0.0", major, major );
    *value = wcsdup_co( buf );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE settings_put_UserAgent( ICoreWebView2Settings9 *iface, LPCWSTR value )
{
    struct settings *settings = impl_from_ICoreWebView2Settings8( iface );
    WCHAR *copy = value ? wcsdup( value ) : NULL;
    struct msg_writer w;

    if (value && *value && !copy) return E_OUTOFMEMORY;
    free( settings->user_agent );
    settings->user_agent = copy;
    if (settings->webview && !settings->webview->closed)
    {
        msg_start( &w, WV2_SET_USER_AGENT, settings->webview->view, 0 );
        msg_add_wstr( &w, value ? value : L"" );
        host_send( settings->webview->host, &w );
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE settings_get_HiddenPdfToolbarItems( ICoreWebView2Settings9 *iface,
        COREWEBVIEW2_PDF_TOOLBAR_ITEMS *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Settings8( iface )->hidden_pdf_toolbar_items;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE settings_put_HiddenPdfToolbarItems( ICoreWebView2Settings9 *iface,
        COREWEBVIEW2_PDF_TOOLBAR_ITEMS value )
{
    impl_from_ICoreWebView2Settings8( iface )->hidden_pdf_toolbar_items = value;
    return S_OK;
}

#include "settings_vtbl.h"

/* The WebView goes; the application may keep its settings */
void settings_detach( ICoreWebView2Settings *iface )
{
    if (iface) impl_from_ICoreWebView2Settings8( (ICoreWebView2Settings9 *)iface )->webview = NULL;
}

HRESULT settings_create( struct webview *webview, ICoreWebView2Settings **out )
{
    struct settings *settings;

    if (!(settings = calloc( 1, sizeof(*settings) ))) return E_OUTOFMEMORY;
    settings->ICoreWebView2Settings8_iface.lpVtbl = &settings_vtbl;
    settings->ref = 1;
    settings->webview = webview;
    settings->script = settings->web_message = settings->default_script_dialogs = settings->status_bar = TRUE;
    settings->dev_tools = settings->default_context_menus = settings->host_objects = TRUE;
    settings->zoom_control = settings->built_in_error_page = settings->browser_accelerator_keys = TRUE;
    settings->general_autofill = settings->pinch_zoom = TRUE;
    settings->swipe_navigation = settings->reputation_checking = TRUE;
    *out = (ICoreWebView2Settings *)&settings->ICoreWebView2Settings8_iface;
    return S_OK;
}
