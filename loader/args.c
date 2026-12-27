/*
 * Arguments of WebView2 events, and deferrals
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
#include "args.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

/* Deferrals: an event completes once its handlers returned and the deferrals they
 * took completed. */

struct deferral
{
    ICoreWebView2Deferral ICoreWebView2Deferral_iface;
    LONG ref;
    struct completion *completion;
    IUnknown *owner;    /* the event arguments holding the completion */
    BOOL completed;
};

static inline struct deferral *impl_from_ICoreWebView2Deferral( ICoreWebView2Deferral *iface )
{
    return CONTAINING_RECORD( iface, struct deferral, ICoreWebView2Deferral_iface );
}

void completion_done( struct completion *completion )
{
    if (!InterlockedDecrement( &completion->pending )) completion->complete( completion );
}

IMPLEMENT_UNKNOWN( deferral, ICoreWebView2Deferral,
{
    if (!object->completed) completion_done( object->completion );
    IUnknown_Release( object->owner );
}, &IID_ICoreWebView2Deferral )

static HRESULT STDMETHODCALLTYPE deferral_Complete( ICoreWebView2Deferral *iface )
{
    struct deferral *deferral = impl_from_ICoreWebView2Deferral( iface );

    if (deferral->completed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    deferral->completed = TRUE;
    completion_done( deferral->completion );
    return S_OK;
}

#include "args_deferral_vtbl.h"

HRESULT deferral_create( struct completion *completion, IUnknown *owner, ICoreWebView2Deferral **out )
{
    struct deferral *deferral;

    if (!out) return E_POINTER;
    if (!(deferral = calloc( 1, sizeof(*deferral) ))) return E_OUTOFMEMORY;
    deferral->ICoreWebView2Deferral_iface.lpVtbl = &deferral_vtbl;
    deferral->ref = 1;
    deferral->completion = completion;
    deferral->owner = owner;
    IUnknown_AddRef( owner );
    InterlockedIncrement( &completion->pending );
    *out = &deferral->ICoreWebView2Deferral_iface;
    return S_OK;
}

/* NavigationStarting */

struct nav_start
{
    ICoreWebView2NavigationStartingEventArgs3 ICoreWebView2NavigationStartingEventArgs3_iface;
    LONG ref;
    WCHAR *uri;
    WCHAR *allowed_ancestors;
    BOOL user, redirect, cancel;
    UINT64 id;
    COREWEBVIEW2_NAVIGATION_KIND kind;
};

static inline struct nav_start *impl_from_ICoreWebView2NavigationStartingEventArgs3(
        ICoreWebView2NavigationStartingEventArgs3 *iface )
{
    return CONTAINING_RECORD( iface, struct nav_start, ICoreWebView2NavigationStartingEventArgs3_iface );
}

IMPLEMENT_UNKNOWN( nav_start, ICoreWebView2NavigationStartingEventArgs3, { free( object->uri ); free( object->allowed_ancestors ); },
                   &IID_ICoreWebView2NavigationStartingEventArgs, &IID_ICoreWebView2NavigationStartingEventArgs2,
                   &IID_ICoreWebView2NavigationStartingEventArgs3 )

static HRESULT STDMETHODCALLTYPE nav_start_get_Uri( ICoreWebView2NavigationStartingEventArgs3 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2NavigationStartingEventArgs3( iface )->uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE nav_start_get_IsUserInitiated( ICoreWebView2NavigationStartingEventArgs3 *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NavigationStartingEventArgs3( iface )->user;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE nav_start_get_IsRedirected( ICoreWebView2NavigationStartingEventArgs3 *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NavigationStartingEventArgs3( iface )->redirect;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE nav_start_get_RequestHeaders( ICoreWebView2NavigationStartingEventArgs3 *iface,
        ICoreWebView2HttpRequestHeaders **request_headers )
{
    (void)iface;
    return web_request_headers_create_empty( request_headers );
}

static HRESULT STDMETHODCALLTYPE nav_start_get_AdditionalAllowedFrameAncestors(
        ICoreWebView2NavigationStartingEventArgs3 *iface, LPWSTR *value )
{
    struct nav_start *args = impl_from_ICoreWebView2NavigationStartingEventArgs3( iface );
    if (!value) return E_POINTER;
    *value = wcsdup_co( args->allowed_ancestors ? args->allowed_ancestors : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE nav_start_put_AdditionalAllowedFrameAncestors(
        ICoreWebView2NavigationStartingEventArgs3 *iface, LPCWSTR value )
{
    struct nav_start *args = impl_from_ICoreWebView2NavigationStartingEventArgs3( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( args->allowed_ancestors );
    args->allowed_ancestors = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE nav_start_get_Cancel( ICoreWebView2NavigationStartingEventArgs3 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NavigationStartingEventArgs3( iface )->cancel;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE nav_start_put_Cancel( ICoreWebView2NavigationStartingEventArgs3 *iface, BOOL value )
{
    impl_from_ICoreWebView2NavigationStartingEventArgs3( iface )->cancel = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE nav_start_get_NavigationId( ICoreWebView2NavigationStartingEventArgs3 *iface,
        UINT64 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NavigationStartingEventArgs3( iface )->id;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE nav_start_get_NavigationKind( ICoreWebView2NavigationStartingEventArgs3 *iface,
        COREWEBVIEW2_NAVIGATION_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NavigationStartingEventArgs3( iface )->kind;
    return S_OK;
}

#include "args_nav_start_vtbl.h"

ICoreWebView2NavigationStartingEventArgs *navigation_starting_args_create( const WCHAR *uri, BOOL user, BOOL redirect,
        UINT64 id, COREWEBVIEW2_NAVIGATION_KIND kind )
{
    struct nav_start *args;

    if (!(args = calloc( 1, sizeof(*args) )) || !(args->uri = wcsdup( uri )))
    {
        free( args );
        return NULL;
    }
    args->ICoreWebView2NavigationStartingEventArgs3_iface.lpVtbl = &nav_start_vtbl;
    args->ref = 1;
    args->user = user;
    args->redirect = redirect;
    args->id = id;
    args->kind = kind;
    return (ICoreWebView2NavigationStartingEventArgs *)&args->ICoreWebView2NavigationStartingEventArgs3_iface;
}

BOOL navigation_starting_args_cancel( ICoreWebView2NavigationStartingEventArgs *iface )
{
    return impl_from_ICoreWebView2NavigationStartingEventArgs3( (ICoreWebView2NavigationStartingEventArgs3 *)iface )->cancel;
}

/* ContentLoading */

struct content_loading
{
    ICoreWebView2ContentLoadingEventArgs ICoreWebView2ContentLoadingEventArgs_iface;
    LONG ref;
    UINT64 id;
    BOOL error;
};

static inline struct content_loading *impl_from_ICoreWebView2ContentLoadingEventArgs(
        ICoreWebView2ContentLoadingEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct content_loading, ICoreWebView2ContentLoadingEventArgs_iface );
}

IMPLEMENT_UNKNOWN( content_loading, ICoreWebView2ContentLoadingEventArgs, {},
                   &IID_ICoreWebView2ContentLoadingEventArgs )

static HRESULT STDMETHODCALLTYPE content_loading_get_IsErrorPage( ICoreWebView2ContentLoadingEventArgs *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContentLoadingEventArgs( iface )->error;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE content_loading_get_NavigationId( ICoreWebView2ContentLoadingEventArgs *iface,
        UINT64 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContentLoadingEventArgs( iface )->id;
    return S_OK;
}

#include "args_content_loading_vtbl.h"

ICoreWebView2ContentLoadingEventArgs *content_loading_args_create( UINT64 id, BOOL is_error )
{
    struct content_loading *args;

    if (!(args = calloc( 1, sizeof(*args) ))) return NULL;
    args->ICoreWebView2ContentLoadingEventArgs_iface.lpVtbl = &content_loading_vtbl;
    args->ref = 1;
    args->id = id;
    args->error = !!is_error;
    return &args->ICoreWebView2ContentLoadingEventArgs_iface;
}

/* NavigationCompleted */

struct nav_completed
{
    ICoreWebView2NavigationCompletedEventArgs2 ICoreWebView2NavigationCompletedEventArgs2_iface;
    LONG ref;
    BOOL success;
    int status;     /* HTTP status, or a net error when failed */
    int http_status;
    UINT64 id;
};

static inline struct nav_completed *impl_from_ICoreWebView2NavigationCompletedEventArgs2(
        ICoreWebView2NavigationCompletedEventArgs2 *iface )
{
    return CONTAINING_RECORD( iface, struct nav_completed, ICoreWebView2NavigationCompletedEventArgs2_iface );
}

IMPLEMENT_UNKNOWN( nav_completed, ICoreWebView2NavigationCompletedEventArgs2, {},
                   &IID_ICoreWebView2NavigationCompletedEventArgs, &IID_ICoreWebView2NavigationCompletedEventArgs2 )

static HRESULT STDMETHODCALLTYPE nav_completed_get_IsSuccess( ICoreWebView2NavigationCompletedEventArgs2 *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NavigationCompletedEventArgs2( iface )->success;
    return S_OK;
}

/* Chromium net errors, as WebView2 reports them */
static COREWEBVIEW2_WEB_ERROR_STATUS web_error_status( int error )
{
    switch (error)
    {
    case -3:   return COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED;   /* ERR_ABORTED */
    case -7:   return COREWEBVIEW2_WEB_ERROR_STATUS_TIMEOUT;              /* ERR_TIMED_OUT */
    case -100: return COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED;   /* ERR_CONNECTION_CLOSED */
    case -101: return COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_RESET;     /* ERR_CONNECTION_RESET */
    case -102: return COREWEBVIEW2_WEB_ERROR_STATUS_CANNOT_CONNECT;       /* ERR_CONNECTION_REFUSED */
    case -104: return COREWEBVIEW2_WEB_ERROR_STATUS_CANNOT_CONNECT;       /* ERR_CONNECTION_FAILED */
    case -105: return COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED; /* ERR_NAME_NOT_RESOLVED */
    case -137: return COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED; /* ERR_NAME_RESOLUTION_FAILED */
    case -106: return COREWEBVIEW2_WEB_ERROR_STATUS_DISCONNECTED;         /* ERR_INTERNET_DISCONNECTED */
    case -103: return COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED;    /* ERR_CONNECTION_ABORTED */
    case -118: return COREWEBVIEW2_WEB_ERROR_STATUS_TIMEOUT;              /* ERR_CONNECTION_TIMED_OUT */
    case -200: return COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_COMMON_NAME_IS_INCORRECT;
    case -201: return COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_EXPIRED;
    case -202: return COREWEBVIEW2_WEB_ERROR_STATUS_CLIENT_CERTIFICATE_CONTAINS_ERRORS;
    default:   return COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
    }
}

static HRESULT STDMETHODCALLTYPE nav_completed_get_WebErrorStatus( ICoreWebView2NavigationCompletedEventArgs2 *iface,
        COREWEBVIEW2_WEB_ERROR_STATUS *value )
{
    struct nav_completed *args = impl_from_ICoreWebView2NavigationCompletedEventArgs2( iface );
    if (!value) return E_POINTER;
    *value = args->success ? COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN : web_error_status( args->status );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE nav_completed_get_NavigationId( ICoreWebView2NavigationCompletedEventArgs2 *iface,
        UINT64 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NavigationCompletedEventArgs2( iface )->id;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE nav_completed_get_HttpStatusCode( ICoreWebView2NavigationCompletedEventArgs2 *iface,
        int *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NavigationCompletedEventArgs2( iface )->http_status;
    return S_OK;
}

#include "args_nav_completed_vtbl.h"

ICoreWebView2NavigationCompletedEventArgs *navigation_completed_args_create( BOOL success, int status, int http_status, UINT64 id )
{
    struct nav_completed *args;

    if (!(args = calloc( 1, sizeof(*args) ))) return NULL;
    args->ICoreWebView2NavigationCompletedEventArgs2_iface.lpVtbl = &nav_completed_vtbl;
    args->ref = 1;
    args->success = success;
    args->status = status;
    args->http_status = http_status;
    args->id = id;
    return (ICoreWebView2NavigationCompletedEventArgs *)&args->ICoreWebView2NavigationCompletedEventArgs2_iface;
}

/* DOMContentLoaded */

struct dom_loaded
{
    ICoreWebView2DOMContentLoadedEventArgs ICoreWebView2DOMContentLoadedEventArgs_iface;
    LONG ref;
    UINT64 id;
};

static inline struct dom_loaded *impl_from_ICoreWebView2DOMContentLoadedEventArgs(
        ICoreWebView2DOMContentLoadedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct dom_loaded, ICoreWebView2DOMContentLoadedEventArgs_iface );
}

IMPLEMENT_UNKNOWN( dom_loaded, ICoreWebView2DOMContentLoadedEventArgs, {},
                   &IID_ICoreWebView2DOMContentLoadedEventArgs )

static HRESULT STDMETHODCALLTYPE dom_loaded_get_NavigationId( ICoreWebView2DOMContentLoadedEventArgs *iface,
        UINT64 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2DOMContentLoadedEventArgs( iface )->id;
    return S_OK;
}

#include "args_dom_loaded_vtbl.h"

ICoreWebView2DOMContentLoadedEventArgs *dom_content_loaded_args_create( UINT64 id )
{
    struct dom_loaded *args;

    if (!(args = calloc( 1, sizeof(*args) ))) return NULL;
    args->ICoreWebView2DOMContentLoadedEventArgs_iface.lpVtbl = &dom_loaded_vtbl;
    args->ref = 1;
    args->id = id;
    return &args->ICoreWebView2DOMContentLoadedEventArgs_iface;
}

/* SourceChanged */

struct source_changed
{
    ICoreWebView2SourceChangedEventArgs ICoreWebView2SourceChangedEventArgs_iface;
    LONG ref;
    BOOL new_document;
};

static inline struct source_changed *impl_from_ICoreWebView2SourceChangedEventArgs(
        ICoreWebView2SourceChangedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct source_changed, ICoreWebView2SourceChangedEventArgs_iface );
}

IMPLEMENT_UNKNOWN( source_changed, ICoreWebView2SourceChangedEventArgs, {},
                   &IID_ICoreWebView2SourceChangedEventArgs )

static HRESULT STDMETHODCALLTYPE source_changed_get_IsNewDocument( ICoreWebView2SourceChangedEventArgs *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2SourceChangedEventArgs( iface )->new_document;
    return S_OK;
}

#include "args_source_changed_vtbl.h"

ICoreWebView2SourceChangedEventArgs *source_changed_args_create( BOOL new_document )
{
    struct source_changed *args;

    if (!(args = calloc( 1, sizeof(*args) ))) return NULL;
    args->ICoreWebView2SourceChangedEventArgs_iface.lpVtbl = &source_changed_vtbl;
    args->ref = 1;
    args->new_document = new_document;
    return &args->ICoreWebView2SourceChangedEventArgs_iface;
}

/* WebMessageReceived */

struct web_message
{
    ICoreWebView2WebMessageReceivedEventArgs2 ICoreWebView2WebMessageReceivedEventArgs2_iface;
    LONG ref;
    WCHAR *source, *json;
};

static inline struct web_message *impl_from_ICoreWebView2WebMessageReceivedEventArgs2(
        ICoreWebView2WebMessageReceivedEventArgs2 *iface )
{
    return CONTAINING_RECORD( iface, struct web_message, ICoreWebView2WebMessageReceivedEventArgs2_iface );
}

IMPLEMENT_UNKNOWN( web_message, ICoreWebView2WebMessageReceivedEventArgs2,
{
    free( object->source );
    free( object->json );
}, &IID_ICoreWebView2WebMessageReceivedEventArgs, &IID_ICoreWebView2WebMessageReceivedEventArgs2 )

static HRESULT STDMETHODCALLTYPE web_message_get_Source( ICoreWebView2WebMessageReceivedEventArgs2 *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2WebMessageReceivedEventArgs2( iface )->source );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE web_message_get_WebMessageAsJson( ICoreWebView2WebMessageReceivedEventArgs2 *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2WebMessageReceivedEventArgs2( iface )->json );
    return *value ? S_OK : E_OUTOFMEMORY;
}

/* the message, if it is a string */
static HRESULT STDMETHODCALLTYPE web_message_TryGetWebMessageAsString(
        ICoreWebView2WebMessageReceivedEventArgs2 *iface, LPWSTR *value )
{
    const WCHAR *json = impl_from_ICoreWebView2WebMessageReceivedEventArgs2( iface )->json, *s;
    WCHAR *p;

    if (!value) return E_POINTER;
    *value = NULL;
    if (json[0] != '"') return E_INVALIDARG;
    if (!(*value = CoTaskMemAlloc( (wcslen( json ) + 1) * sizeof(WCHAR) ))) return E_OUTOFMEMORY;
    for (s = json + 1, p = *value; *s && *s != '"'; s++)
    {
        if (*s != '\\') { *p++ = *s; continue; }
        switch (*++s)
        {
        case 'n': *p++ = '\n'; break;
        case 'r': *p++ = '\r'; break;
        case 't': *p++ = '\t'; break;
        case 'b': *p++ = '\b'; break;
        case 'f': *p++ = '\f'; break;
        case 'u':
        {
            WCHAR hex[5] = {0};
            if (wcslen( s + 1 ) < 4) break;
            memcpy( hex, s + 1, 4 * sizeof(WCHAR) );
            *p++ = (WCHAR)wcstoul( hex, NULL, 16 );
            s += 4;
            break;
        }
        case 0: s--; break;
        default: *p++ = *s; break;
        }
    }
    *p = 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE web_message_get_AdditionalObjects(
        ICoreWebView2WebMessageReceivedEventArgs2 *iface, ICoreWebView2ObjectCollectionView **value )
{
    (void)iface;
    return object_collection_view_create_empty( value );
}

#include "args_web_message_vtbl.h"

ICoreWebView2WebMessageReceivedEventArgs *web_message_args_create( const WCHAR *source, const WCHAR *json )
{
    struct web_message *args;

    if (!(args = calloc( 1, sizeof(*args) ))) return NULL;
    args->ICoreWebView2WebMessageReceivedEventArgs2_iface.lpVtbl = &web_message_vtbl;
    args->ref = 1;
    if (!(args->source = wcsdup( source )) || !(args->json = wcsdup( json )))
    {
        free( args->source );
        free( args );
        return NULL;
    }
    return (ICoreWebView2WebMessageReceivedEventArgs *)&args->ICoreWebView2WebMessageReceivedEventArgs2_iface;
}

/* NewWindowRequested */

struct new_window
{
    ICoreWebView2NewWindowRequestedEventArgs3 ICoreWebView2NewWindowRequestedEventArgs3_iface;
    LONG ref;
    WCHAR *uri, *name, *frame_name, *frame_source;
    BOOL user, handled;
    BOOL has_position, has_size;
    BOOL menu_bar, status_bar, toolbar, scrollbars;
    UINT32 left, top, width, height;
    ICoreWebView2 *new_window;
    struct completion completion;
    void (*done)( void *, BOOL );
    void *context;
};

static inline struct new_window *impl_from_ICoreWebView2NewWindowRequestedEventArgs3(
        ICoreWebView2NewWindowRequestedEventArgs3 *iface )
{
    return CONTAINING_RECORD( iface, struct new_window, ICoreWebView2NewWindowRequestedEventArgs3_iface );
}

IMPLEMENT_UNKNOWN( new_window, ICoreWebView2NewWindowRequestedEventArgs3,
{
    free( object->uri );
    free( object->name );
    free( object->frame_name );
    free( object->frame_source );
    if (object->new_window) ICoreWebView2_Release( object->new_window );
}, &IID_ICoreWebView2NewWindowRequestedEventArgs, &IID_ICoreWebView2NewWindowRequestedEventArgs2,
   &IID_ICoreWebView2NewWindowRequestedEventArgs3 )

static HRESULT STDMETHODCALLTYPE new_window_get_Uri( ICoreWebView2NewWindowRequestedEventArgs3 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface )->uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE new_window_put_NewWindow( ICoreWebView2NewWindowRequestedEventArgs3 *iface,
        ICoreWebView2 *value )
{
    struct new_window *args = impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface );

    if (args->new_window) ICoreWebView2_Release( args->new_window );
    if ((args->new_window = value)) ICoreWebView2_AddRef( value );
    args->handled = TRUE;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE new_window_get_NewWindow( ICoreWebView2NewWindowRequestedEventArgs3 *iface,
        ICoreWebView2 **value )
{
    struct new_window *args = impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface );
    if (!value) return E_POINTER;
    if ((*value = args->new_window)) ICoreWebView2_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE new_window_put_Handled( ICoreWebView2NewWindowRequestedEventArgs3 *iface, BOOL value )
{
    impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface )->handled = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE new_window_get_Handled( ICoreWebView2NewWindowRequestedEventArgs3 *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface )->handled;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE new_window_get_IsUserInitiated( ICoreWebView2NewWindowRequestedEventArgs3 *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface )->user;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE new_window_GetDeferral( ICoreWebView2NewWindowRequestedEventArgs3 *iface,
        ICoreWebView2Deferral **deferral )
{
    struct new_window *args = impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

static HRESULT STDMETHODCALLTYPE new_window_get_WindowFeatures( ICoreWebView2NewWindowRequestedEventArgs3 *iface,
        ICoreWebView2WindowFeatures **value )
{
    struct new_window *args = impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface );
    return window_features_create_ex( args->has_position, args->left, args->top,
            args->has_size, args->width, args->height,
            args->menu_bar, args->status_bar, args->toolbar, args->scrollbars, value );
}

static HRESULT STDMETHODCALLTYPE new_window_get_Name( ICoreWebView2NewWindowRequestedEventArgs3 *iface, LPWSTR *value )
{
    struct new_window *args = impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface );
    if (!value) return E_POINTER;
    *value = wcsdup_co( args->name ? args->name : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE new_window_get_OriginalSourceFrameInfo(
        ICoreWebView2NewWindowRequestedEventArgs3 *iface, ICoreWebView2FrameInfo **frame_info )
{
    struct new_window *args = impl_from_ICoreWebView2NewWindowRequestedEventArgs3( iface );
    return frame_info_create( args->frame_name ? args->frame_name : L"",
                              args->frame_source ? args->frame_source : L"", frame_info );
}

#include "args_new_window_vtbl.h"

static void new_window_complete( struct completion *completion )
{
    struct new_window *args = CONTAINING_RECORD( completion, struct new_window, completion );
    if (args->new_window && args->uri && *args->uri)
        webview_navigate_opened( args->new_window, args->uri );
    args->done( args->context, args->handled );
    ICoreWebView2NewWindowRequestedEventArgs3_Release( &args->ICoreWebView2NewWindowRequestedEventArgs3_iface );
}

ICoreWebView2NewWindowRequestedEventArgs *new_window_args_create( const WCHAR *uri, BOOL user,
        const WCHAR *name, const WCHAR *frame_name, const WCHAR *frame_source,
        BOOL has_position, UINT32 left, UINT32 top, BOOL has_size, UINT32 width, UINT32 height,
        BOOL menu_bar, BOOL status_bar, BOOL toolbar, BOOL scrollbars,
        void (*done)( void *, BOOL ), void *context )
{
    struct new_window *args;

    if (!(args = calloc( 1, sizeof(*args) ))) return NULL;
    if (!(args->uri = wcsdup( uri )) ||
        !(args->name = wcsdup( name ? name : L"" )) ||
        !(args->frame_name = wcsdup( frame_name ? frame_name : L"" )) ||
        !(args->frame_source = wcsdup( frame_source ? frame_source : L"" )))
    {
        if (args->uri) free( args->uri );
        if (args->name) free( args->name );
        if (args->frame_name) free( args->frame_name );
        if (args->frame_source) free( args->frame_source );
        free( args );
        return NULL;
    }
    args->ICoreWebView2NewWindowRequestedEventArgs3_iface.lpVtbl = &new_window_vtbl;
    args->ref = 2;  /* one for the completion */
    args->user = user;
    args->has_position = has_position;
    args->left = left;
    args->top = top;
    args->has_size = has_size;
    args->width = width;
    args->height = height;
    args->menu_bar = menu_bar;
    args->status_bar = status_bar;
    args->toolbar = toolbar;
    args->scrollbars = scrollbars;
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = new_window_complete;
    return (ICoreWebView2NewWindowRequestedEventArgs *)&args->ICoreWebView2NewWindowRequestedEventArgs3_iface;
}

void new_window_args_complete( ICoreWebView2NewWindowRequestedEventArgs *iface )
{
    struct new_window *args = impl_from_ICoreWebView2NewWindowRequestedEventArgs3(
            (ICoreWebView2NewWindowRequestedEventArgs3 *)iface );
    completion_done( &args->completion );
}

/* AcceleratorKeyPressed */

struct accel
{
    ICoreWebView2AcceleratorKeyPressedEventArgs2 ICoreWebView2AcceleratorKeyPressedEventArgs2_iface;
    LONG ref;
    BOOL down, system, handled, browser_accelerator;
    UINT vk, modifiers;
};

static inline struct accel *impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2(
        ICoreWebView2AcceleratorKeyPressedEventArgs2 *iface )
{
    return CONTAINING_RECORD( iface, struct accel, ICoreWebView2AcceleratorKeyPressedEventArgs2_iface );
}

IMPLEMENT_UNKNOWN( accel, ICoreWebView2AcceleratorKeyPressedEventArgs2, {},
                   &IID_ICoreWebView2AcceleratorKeyPressedEventArgs, &IID_ICoreWebView2AcceleratorKeyPressedEventArgs2 )

static HRESULT STDMETHODCALLTYPE accel_get_KeyEventKind( ICoreWebView2AcceleratorKeyPressedEventArgs2 *iface,
        COREWEBVIEW2_KEY_EVENT_KIND *value )
{
    struct accel *args = impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2( iface );
    if (!value) return E_POINTER;
    if (args->system) *value = args->down ? COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN : COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_UP;
    else *value = args->down ? COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN : COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE accel_get_VirtualKey( ICoreWebView2AcceleratorKeyPressedEventArgs2 *iface, UINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2( iface )->vk;
    return S_OK;
}

static BOOL is_extended_key( UINT vk )
{
    switch (vk)
    {
    case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_DIVIDE: case VK_NUMLOCK:
    case VK_RCONTROL: case VK_RMENU: case VK_LWIN: case VK_RWIN: case VK_APPS:
        return TRUE;
    }
    return FALSE;
}

static HRESULT STDMETHODCALLTYPE accel_get_KeyEventLParam( ICoreWebView2AcceleratorKeyPressedEventArgs2 *iface,
        INT *value )
{
    struct accel *args = impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2( iface );
    UINT lparam = 1 | (MapVirtualKeyW( args->vk, MAPVK_VK_TO_VSC ) << 16);

    if (!value) return E_POINTER;
    if (is_extended_key( args->vk )) lparam |= 1 << 24;
    if (args->modifiers & WV2_MOD_ALT) lparam |= 1 << 29;
    if (!args->down) lparam |= (1u << 30) | (1u << 31);
    *value = lparam;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE accel_get_PhysicalKeyStatus( ICoreWebView2AcceleratorKeyPressedEventArgs2 *iface,
        COREWEBVIEW2_PHYSICAL_KEY_STATUS *value )
{
    struct accel *args = impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2( iface );

    if (!value) return E_POINTER;
    value->RepeatCount = 1;
    value->ScanCode = MapVirtualKeyW( args->vk, MAPVK_VK_TO_VSC );
    value->IsExtendedKey = is_extended_key( args->vk );
    value->IsMenuKeyDown = !!(args->modifiers & WV2_MOD_ALT);
    value->WasKeyDown = !args->down;
    value->IsKeyReleased = !args->down;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE accel_get_Handled( ICoreWebView2AcceleratorKeyPressedEventArgs2 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2( iface )->handled;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE accel_put_Handled( ICoreWebView2AcceleratorKeyPressedEventArgs2 *iface, BOOL value )
{
    impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2( iface )->handled = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE accel_get_IsBrowserAcceleratorKeyEnabled(
        ICoreWebView2AcceleratorKeyPressedEventArgs2 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2( iface )->browser_accelerator;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE accel_put_IsBrowserAcceleratorKeyEnabled(
        ICoreWebView2AcceleratorKeyPressedEventArgs2 *iface, BOOL value )
{
    impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2( iface )->browser_accelerator = !!value;
    return S_OK;
}

#include "args_accel_vtbl.h"

ICoreWebView2AcceleratorKeyPressedEventArgs *accelerator_args_create( BOOL down, UINT vk, UINT modifiers, BOOL system,
                                                                        BOOL browser_key )
{
    struct accel *args;

    if (!(args = calloc( 1, sizeof(*args) ))) return NULL;
    args->ICoreWebView2AcceleratorKeyPressedEventArgs2_iface.lpVtbl = &accel_vtbl;
    args->ref = 1;
    args->down = down;
    args->vk = vk;
    args->modifiers = modifiers;
    args->system = system;
    args->browser_accelerator = browser_key;
    return (ICoreWebView2AcceleratorKeyPressedEventArgs *)&args->ICoreWebView2AcceleratorKeyPressedEventArgs2_iface;
}

BOOL accelerator_args_handled( ICoreWebView2AcceleratorKeyPressedEventArgs *iface, BOOL *browser_key )
{
    struct accel *args = impl_from_ICoreWebView2AcceleratorKeyPressedEventArgs2(
            (ICoreWebView2AcceleratorKeyPressedEventArgs2 *)iface );
    *browser_key = args->browser_accelerator;
    return args->handled;
}
