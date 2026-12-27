/*
 * CoreWebView2Frame objects and frame-created event arguments
 *
 * Copyright 2026 Jabern
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include "private.h"
#include "args.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

/* A host object added to an iframe, for the origins listed */
struct frame_host_object
{
    struct list entry;
    WCHAR *name;
    VARIANT object;
    WCHAR **origins;    /* normalized; "*" is every origin */
    UINT32 count;
};

struct frame_obj
{
    ICoreWebView2Frame8 iface;
    LONG ref;
    struct host *host;
    struct webview *webview;
    UINT view;
    UINT32 id;
    WCHAR *name;
    UINT64 navigation_id;
    BOOL destroyed;
    BOOL registered;
    struct list *owner_list;
    struct list entry;
    struct list host_objects;   /* struct frame_host_object */
    struct event_list name_changed, destroyed_event, navigation_starting, content_loading,
                      navigation_completed, dom_content_loaded, web_message_received,
                      permission_requested, screen_capture_starting, frame_created, worker_created;
};

static inline struct frame_obj *impl_from_ICoreWebView2Frame8( ICoreWebView2Frame8 *iface )
{
    return CONTAINING_RECORD( iface, struct frame_obj, iface );
}

static void frame_host_object_free( struct frame_host_object *entry )
{
    UINT32 i;
    list_remove( &entry->entry );
    free( entry->name );
    VariantClear( &entry->object );
    for (i = 0; i < entry->count; i++) free( entry->origins[i] );
    free( entry->origins );
    free( entry );
}

static void frame_host_objects_clear( struct list *objects )
{
    while (!list_empty( objects ))
        frame_host_object_free( LIST_ENTRY( list_head( objects ), struct frame_host_object, entry ) );
}

IMPLEMENT_UNKNOWN( frame_obj, ICoreWebView2Frame8,
{
    if (object->registered && object->owner_list) list_remove( &object->entry );
    frame_host_objects_clear( &object->host_objects );
    if (object->host) host_release( object->host );
    free( object->name );
    event_list_clear( &object->name_changed );
    event_list_clear( &object->destroyed_event );
    event_list_clear( &object->navigation_starting );
    event_list_clear( &object->content_loading );
    event_list_clear( &object->navigation_completed );
    event_list_clear( &object->dom_content_loaded );
    event_list_clear( &object->web_message_received );
    event_list_clear( &object->permission_requested );
    event_list_clear( &object->screen_capture_starting );
    event_list_clear( &object->frame_created );
    event_list_clear( &object->worker_created );
}, &IID_ICoreWebView2Frame, &IID_ICoreWebView2Frame2, &IID_ICoreWebView2Frame3,
   &IID_ICoreWebView2Frame4, &IID_ICoreWebView2Frame5,
   &IID_ICoreWebView2Frame6, &IID_ICoreWebView2Frame7, &IID_ICoreWebView2Frame8 )

static HRESULT STDMETHODCALLTYPE frame_obj_get_Name( ICoreWebView2Frame8 *iface, LPWSTR *name )
{
    if (!name) return E_POINTER;
    *name = wcsdup_co( impl_from_ICoreWebView2Frame8( iface )->name );
    return *name ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_NameChanged( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameNameChangedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Frame8( iface )->name_changed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_NameChanged( ICoreWebView2Frame8 *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Frame8( iface )->name_changed, token );
}

/* An origin as the host reports a frame's: "scheme://host[:port]" in lower case, without
 * the scheme's default port; "file://" for every local file. NULL when it is not one. */
WCHAR *origin_normalize( const WCHAR *origin )
{
    const WCHAR *sep, *end;
    WCHAR *ret, *p;
    size_t len;

    if (!origin || !(sep = wcsstr( origin, L"://" )) || sep == origin) return NULL;
    if (!wcsnicmp( origin, L"file://", 7 )) return wcsdup( L"file://" );
    end = sep + 3;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    if (end == sep + 3) return NULL;
    len = end - origin;
    if (!(ret = malloc( (len + 1) * sizeof(WCHAR) ))) return NULL;
    memcpy( ret, origin, len * sizeof(WCHAR) );
    ret[len] = 0;
    for (p = ret; *p; p++) *p = towlower( *p );
    len = wcslen( ret );
    if (!wcsncmp( ret, L"http://", 7 ) && len > 3 && !wcscmp( ret + len - 3, L":80" )) ret[len - 3] = 0;
    if (!wcsncmp( ret, L"https://", 8 ) && len > 4 && !wcscmp( ret + len - 4, L":443" )) ret[len - 4] = 0;
    return ret;
}

/* the names of the frame's host objects, for the host to give its script */
static void frame_send_host_objects( struct frame_obj *frame )
{
    struct frame_host_object *entry;
    struct msg_writer w;

    if (!frame->host) return;
    msg_start( &w, WV2_SET_FRAME_HOST_OBJECTS, frame->view, 0 );
    msg_add_int( &w, frame->id );
    LIST_FOR_EACH_ENTRY( entry, &frame->host_objects, struct frame_host_object, entry )
        msg_add_wstr( &w, entry->name );
    host_send( frame->host, &w );
}

static struct frame_host_object *frame_find_host_object( struct frame_obj *frame, const WCHAR *name )
{
    struct frame_host_object *entry;
    LIST_FOR_EACH_ENTRY( entry, &frame->host_objects, struct frame_host_object, entry )
        if (!wcscmp( entry->name, name )) return entry;
    return NULL;
}

static HRESULT STDMETHODCALLTYPE frame_obj_AddHostObjectToScriptWithOrigins( ICoreWebView2Frame8 *iface,
        LPCWSTR name, VARIANT *object, UINT32 origins_count, LPCWSTR *origins )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    struct frame_host_object *entry, *old;
    UINT32 i;
    HRESULT hr;

    TRACE( "%p %s %u\n", iface, debugstr_w( name ), origins_count );
    if (!name || !object || (origins_count && !origins)) return E_INVALIDARG;
    if (!*name || name[0] == '@') return E_INVALIDARG;
    if (frame->destroyed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!(entry = calloc( 1, sizeof(*entry) ))) return E_OUTOFMEMORY;
    list_init( &entry->entry );
    VariantInit( &entry->object );
    if (!(entry->name = wcsdup( name )) ||
        (origins_count && !(entry->origins = calloc( origins_count, sizeof(*entry->origins) ))))
    {
        frame_host_object_free( entry );
        return E_OUTOFMEMORY;
    }
    for (i = 0; i < origins_count; i++, entry->count++)
    {
        entry->origins[i] = origins[i] && !wcscmp( origins[i], L"*" ) ? wcsdup( L"*" ) : origin_normalize( origins[i] );
        if (!entry->origins[i])
        {
            frame_host_object_free( entry );
            return E_INVALIDARG;   /* a malformed origin */
        }
    }
    if (FAILED(hr = VariantCopy( &entry->object, object )))
    {
        frame_host_object_free( entry );
        return hr;
    }
    if ((old = frame_find_host_object( frame, name ))) frame_host_object_free( old );
    list_add_tail( &frame->host_objects, &entry->entry );
    frame_send_host_objects( frame );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE frame_obj_RemoveHostObjectFromScript( ICoreWebView2Frame8 *iface, LPCWSTR name )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    struct frame_host_object *entry;

    if (!name) return E_INVALIDARG;
    if (frame->destroyed) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if ((entry = frame_find_host_object( frame, name )))
    {
        frame_host_object_free( entry );
        frame_send_host_objects( frame );
    }
    return S_OK;
}

/* The frame's host object by name, if the document's origin is one of those it was added for */
IDispatch *frame_obj_host_object( struct list *frames, UINT32 id, const WCHAR *name, const WCHAR *origin )
{
    struct frame_obj *frame;
    struct frame_host_object *entry;
    WCHAR *normal = origin_normalize( origin );
    IDispatch *ret = NULL;
    UINT32 i;

    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id || frame->destroyed) continue;
        if (!(entry = frame_find_host_object( frame, name ))) break;
        if (V_VT( &entry->object ) != VT_DISPATCH || !V_DISPATCH( &entry->object )) break;
        for (i = 0; i < entry->count && !ret; i++)
            if (!wcscmp( entry->origins[i], L"*" ) || (normal && !wcscmp( entry->origins[i], normal )))
                ret = V_DISPATCH( &entry->object );
        break;
    }
    if (ret) IDispatch_AddRef( ret );
    free( normal );
    return ret;
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_Destroyed( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameDestroyedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Frame8( iface )->destroyed_event, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_Destroyed( ICoreWebView2Frame8 *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Frame8( iface )->destroyed_event, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_IsDestroyed( ICoreWebView2Frame8 *iface, BOOL *destroyed )
{
    if (!destroyed) return E_POINTER;
    *destroyed = impl_from_ICoreWebView2Frame8( iface )->destroyed;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_NavigationStarting( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameNavigationStartingEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Frame8( iface )->navigation_starting, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_NavigationStarting( ICoreWebView2Frame8 *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Frame8( iface )->navigation_starting, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_ContentLoading( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameContentLoadingEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Frame8( iface )->content_loading, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_ContentLoading( ICoreWebView2Frame8 *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Frame8( iface )->content_loading, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_NavigationCompleted( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameNavigationCompletedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Frame8( iface )->navigation_completed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_NavigationCompleted( ICoreWebView2Frame8 *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Frame8( iface )->navigation_completed, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_DOMContentLoaded( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameDOMContentLoadedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Frame8( iface )->dom_content_loaded, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_DOMContentLoaded( ICoreWebView2Frame8 *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Frame8( iface )->dom_content_loaded, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_ExecuteScript( ICoreWebView2Frame8 *iface, LPCWSTR java_script,
        ICoreWebView2ExecuteScriptCompletedHandler *handler )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    if (!java_script) return E_INVALIDARG;
    if (!handler) return E_POINTER;
    if (frame->destroyed || !frame->webview) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    return webview_frame_execute_script( frame->webview, frame->id, java_script, handler );
}

static HRESULT STDMETHODCALLTYPE frame_obj_PostWebMessageAsJson( ICoreWebView2Frame8 *iface, LPCWSTR json )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    if (!json_valid_w( json )) return E_INVALIDARG;
    if (frame->destroyed || !frame->webview) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    return webview_frame_post_message( frame->webview, frame->id, json );
}

static HRESULT STDMETHODCALLTYPE frame_obj_PostWebMessageAsString( ICoreWebView2Frame8 *iface, LPCWSTR message )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    if (!message) return E_INVALIDARG;
    if (frame->destroyed || !frame->webview) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    return webview_frame_post_message_string( frame->webview, frame->id, message );
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_WebMessageReceived( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameWebMessageReceivedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Frame8( iface )->web_message_received, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_WebMessageReceived( ICoreWebView2Frame8 *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Frame8( iface )->web_message_received, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_DedicatedWorkerCreated( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameDedicatedWorkerCreatedEventHandler *handler, EventRegistrationToken *token )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    HRESULT hr = event_add( &frame->worker_created, (IUnknown *)handler, token );
    if (SUCCEEDED(hr) && frame->webview) webview_update_event_flags( frame->webview );
    return hr;
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_DedicatedWorkerCreated( ICoreWebView2Frame8 *iface,
        EventRegistrationToken token )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    HRESULT hr = event_remove( &frame->worker_created, token );
    if (frame->webview) webview_update_event_flags( frame->webview );
    return hr;
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_FrameCreated( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameChildFrameCreatedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Frame8( iface )->frame_created, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_FrameCreated( ICoreWebView2Frame8 *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Frame8( iface )->frame_created, token );
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_ScreenCaptureStarting( ICoreWebView2Frame8 *iface,
        ICoreWebView2FrameScreenCaptureStartingEventHandler *handler, EventRegistrationToken *token )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    HRESULT hr = event_add( &frame->screen_capture_starting, (IUnknown *)handler, token );
    if (SUCCEEDED(hr) && frame->webview) webview_update_event_flags( frame->webview );
    return hr;
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_ScreenCaptureStarting( ICoreWebView2Frame8 *iface,
        EventRegistrationToken token )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    HRESULT hr = event_remove( &frame->screen_capture_starting, token );
    if (frame->webview) webview_update_event_flags( frame->webview );
    return hr;
}

static HRESULT STDMETHODCALLTYPE frame_obj_add_PermissionRequested( ICoreWebView2Frame8 *iface,
        ICoreWebView2FramePermissionRequestedEventHandler *handler, EventRegistrationToken *token )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    HRESULT hr = event_add( &frame->permission_requested, (IUnknown *)handler, token );
    if (SUCCEEDED(hr) && frame->webview) webview_update_event_flags( frame->webview );
    return hr;
}

static HRESULT STDMETHODCALLTYPE frame_obj_remove_PermissionRequested( ICoreWebView2Frame8 *iface,
        EventRegistrationToken token )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    HRESULT hr = event_remove( &frame->permission_requested, token );
    if (frame->webview) webview_update_event_flags( frame->webview );
    return hr;
}

static HRESULT STDMETHODCALLTYPE frame_obj_PostSharedBufferToScript( ICoreWebView2Frame8 *iface,
        ICoreWebView2SharedBuffer *buffer, COREWEBVIEW2_SHARED_BUFFER_ACCESS access,
        LPCWSTR additional_data )
{
    struct frame_obj *frame = impl_from_ICoreWebView2Frame8( iface );
    if (!buffer) return E_INVALIDARG;
    if (frame->destroyed || !frame->webview) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    return webview_frame_post_shared_buffer( frame->webview, frame->id, buffer, access, additional_data );
}

static HRESULT STDMETHODCALLTYPE frame_obj_get_FrameId( ICoreWebView2Frame8 *iface, UINT32 *id )
{
    if (!id) return E_POINTER;
    *id = impl_from_ICoreWebView2Frame8( iface )->id;
    return S_OK;
}

#include "extra_frame_obj_vtbl.h"

HRESULT frame_obj_create( struct webview *webview, struct host *host, UINT view, struct list *frames, UINT32 id,
        const WCHAR *name, ICoreWebView2Frame **out )
{
    struct frame_obj *frame;
    if (!out) return E_POINTER;
    if (!(frame = calloc( 1, sizeof(*frame) ))) return E_OUTOFMEMORY;
    frame->iface.lpVtbl = &frame_obj_vtbl;
    frame->ref = frames ? 2 : 1;   /* one reference for the caller and one for the owner's list */
    frame->host = host;
    if (host) host_add_ref( host );
    frame->webview = webview;
    frame->view = view;
    frame->id = id;
    frame->name = wcsdup( name ? name : L"" );
    list_init( &frame->host_objects );
    event_list_init( &frame->name_changed );
    event_list_init( &frame->destroyed_event );
    event_list_init( &frame->navigation_starting );
    event_list_init( &frame->content_loading );
    event_list_init( &frame->navigation_completed );
    event_list_init( &frame->dom_content_loaded );
    event_list_init( &frame->web_message_received );
    event_list_init( &frame->permission_requested );
    event_list_init( &frame->screen_capture_starting );
    event_list_init( &frame->frame_created );
    event_list_init( &frame->worker_created );
    if (!frame->name) { free( frame ); return E_OUTOFMEMORY; }
    if (frames)
    {
        frame->owner_list = frames;
        list_add_tail( frames, &frame->entry );
        frame->registered = TRUE;
    }
    *out = (ICoreWebView2Frame *)&frame->iface;
    return S_OK;
}

void frames_clear( struct list *frames )
{
    struct frame_obj *frame, *next;
    LIST_FOR_EACH_ENTRY_SAFE( frame, next, frames, struct frame_obj, entry )
    {
        list_remove( &frame->entry );
        frame->registered = FALSE;
        frame->owner_list = NULL;
        if (frame->webview) webview_update_event_flags( frame->webview );
        frame->webview = NULL;
        frame->destroyed = TRUE;
        frame_host_objects_clear( &frame->host_objects );
        ICoreWebView2Frame8_Release( &frame->iface );
    }
}

void frame_obj_destroy( struct list *frames, UINT32 id )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed)
        {
            struct webview *owner = frame->webview;
            frame->destroyed = TRUE;
            frame->webview = NULL;
            frame_host_objects_clear( &frame->host_objects );
            event_invoke( &frame->destroyed_event, (IUnknown *)&frame->iface, NULL );
            if (owner) webview_update_event_flags( owner );
        }
        if (frame->registered) list_remove( &frame->entry );
        frame->registered = FALSE;
        frame->owner_list = NULL;
        ICoreWebView2Frame8_Release( &frame->iface );
        break;
    }
}

void frame_obj_update_name( struct list *frames, UINT32 id, const WCHAR *name )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        free( frame->name );
        frame->name = wcsdup( name ? name : L"" );
        event_invoke( &frame->name_changed, (IUnknown *)&frame->iface, NULL );
        break;
    }
}

struct frame_created_args
{
    ICoreWebView2FrameCreatedEventArgs iface;
    LONG ref;
    ICoreWebView2Frame *frame;
};

static inline struct frame_created_args *impl_from_ICoreWebView2FrameCreatedEventArgs(
        ICoreWebView2FrameCreatedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct frame_created_args, iface );
}

IMPLEMENT_UNKNOWN( frame_created_args, ICoreWebView2FrameCreatedEventArgs,
{
    if (object->frame) ICoreWebView2Frame_Release( object->frame );
}, &IID_ICoreWebView2FrameCreatedEventArgs )

static HRESULT STDMETHODCALLTYPE frame_created_args_get_Frame( ICoreWebView2FrameCreatedEventArgs *iface,
        ICoreWebView2Frame **frame )
{
    struct frame_created_args *args = impl_from_ICoreWebView2FrameCreatedEventArgs( iface );
    if (!frame) return E_POINTER;
    *frame = args->frame;
    if (*frame) ICoreWebView2Frame_AddRef( *frame );
    return S_OK;
}

#include "extra_frame_created_args_vtbl.h"

HRESULT frame_created_args_create( ICoreWebView2Frame *frame, ICoreWebView2FrameCreatedEventArgs **out )
{
    struct frame_created_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->iface.lpVtbl = &frame_created_args_vtbl;
    args->ref = 1;
    args->frame = frame;
    if (frame) ICoreWebView2Frame_AddRef( frame );
    *out = &args->iface;
    return S_OK;
}

void frame_obj_web_message( struct list *frames, UINT32 id, IUnknown *args )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed)
            event_invoke( &frame->web_message_received, (IUnknown *)&frame->iface, args );
        break;
    }
}

/* A navigation of an iframe: raised on the WebView, then on the frame. A frame with handlers of
 * its own decides alone whether it is cancelled, as in Edge. */
BOOL frame_obj_navigation_starting( struct list *frames, UINT32 id, const WCHAR *uri, BOOL user, BOOL redirect,
                                    UINT64 navigation_id, struct event_list *webview_event, IUnknown *sender )
{
    struct frame_obj *frame;
    ICoreWebView2NavigationStartingEventArgs *args;
    BOOL cancel = FALSE;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (frame->destroyed) return FALSE;
        if (!navigation_id) navigation_id = frame->navigation_id + 1;  /* an older host */
        frame->navigation_id = navigation_id;
        ICoreWebView2Frame8_AddRef( &frame->iface );  /* a handler may release the last reference */
        if (event_has_handlers( webview_event ) &&
            (args = navigation_starting_args_create( uri ? uri : L"", user, redirect, navigation_id,
                                                     COREWEBVIEW2_NAVIGATION_KIND_NEW_DOCUMENT )))
        {
            event_invoke( webview_event, sender, (IUnknown *)args );
            cancel = navigation_starting_args_cancel( args );
            ICoreWebView2NavigationStartingEventArgs_Release( args );
        }
        if (!frame->destroyed && event_has_handlers( &frame->navigation_starting ) &&
            (args = navigation_starting_args_create( uri ? uri : L"", user, redirect, navigation_id,
                                                     COREWEBVIEW2_NAVIGATION_KIND_NEW_DOCUMENT )))
        {
            event_invoke( &frame->navigation_starting, (IUnknown *)&frame->iface, (IUnknown *)args );
            cancel = navigation_starting_args_cancel( args );
            ICoreWebView2NavigationStartingEventArgs_Release( args );
        }
        ICoreWebView2Frame8_Release( &frame->iface );
        return cancel;
    }
    return FALSE;
}

void frame_obj_content_loading( struct list *frames, UINT32 id, UINT64 navigation_id )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed && event_has_handlers( &frame->content_loading ))
        {
            ICoreWebView2ContentLoadingEventArgs *args = content_loading_args_create( navigation_id ? navigation_id : frame->navigation_id, FALSE );
            if (args)
            {
                event_invoke( &frame->content_loading, (IUnknown *)&frame->iface, (IUnknown *)args );
                ICoreWebView2ContentLoadingEventArgs_Release( args );
            }
        }
        return;
    }
}

void frame_obj_dom_content_loaded( struct list *frames, UINT32 id, UINT64 navigation_id )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed && event_has_handlers( &frame->dom_content_loaded ))
        {
            ICoreWebView2DOMContentLoadedEventArgs *args = dom_content_loaded_args_create( navigation_id ? navigation_id : frame->navigation_id );
            if (args)
            {
                event_invoke( &frame->dom_content_loaded, (IUnknown *)&frame->iface, (IUnknown *)args );
                ICoreWebView2DOMContentLoadedEventArgs_Release( args );
            }
        }
        return;
    }
}

void frame_obj_navigation_completed( struct list *frames, UINT32 id, BOOL success, int status, UINT64 navigation_id,
                                     struct event_list *webview_event, IUnknown *sender )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        ICoreWebView2NavigationCompletedEventArgs *args;

        if (frame->id != id) continue;
        if (frame->destroyed) return;
        if (!navigation_id) navigation_id = frame->navigation_id;
        if (!(args = navigation_completed_args_create( success, status, max( status, 0 ), navigation_id ))) return;
        ICoreWebView2Frame8_AddRef( &frame->iface );  /* a handler may release the last reference */
        event_invoke( webview_event, sender, (IUnknown *)args );
        if (!frame->destroyed)
            event_invoke( &frame->navigation_completed, (IUnknown *)&frame->iface, (IUnknown *)args );
        ICoreWebView2Frame8_Release( &frame->iface );
        ICoreWebView2NavigationCompletedEventArgs_Release( args );
        return;
    }
}

BOOL frame_obj_has_permission_handlers( struct list *frames, UINT32 id )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        return !frame->destroyed && event_has_handlers( &frame->permission_requested );
    }
    return FALSE;
}

BOOL frames_have_permission_handlers( struct list *frames )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
        if (!frame->destroyed && event_has_handlers( &frame->permission_requested )) return TRUE;
    return FALSE;
}

BOOL frames_have_screen_capture_handlers( struct list *frames )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
        if (!frame->destroyed && event_has_handlers( &frame->screen_capture_starting )) return TRUE;
    return FALSE;
}

void frame_obj_screen_capture_starting( struct list *frames, UINT32 id, IUnknown *args )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed)
            event_invoke( &frame->screen_capture_starting, (IUnknown *)&frame->iface, args );
        break;
    }
}

BOOL frames_have_worker_handlers( struct list *frames )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
        if (!frame->destroyed && event_has_handlers( &frame->worker_created )) return TRUE;
    return FALSE;
}

void frame_obj_dedicated_worker_created( struct list *frames, UINT32 id, IUnknown *args )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed) event_invoke( &frame->worker_created, (IUnknown *)&frame->iface, args );
        break;
    }
}

void frame_obj_child_created( struct list *frames, UINT32 parent, IUnknown *args )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != parent) continue;
        if (!frame->destroyed) event_invoke( &frame->frame_created, (IUnknown *)&frame->iface, args );
        break;
    }
}

const WCHAR *frame_obj_name( struct list *frames, UINT32 id )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
        if (frame->id == id) return frame->name;
    return NULL;
}

void frame_obj_permission_requested( struct list *frames, UINT32 id, IUnknown *args )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed)
            event_invoke( &frame->permission_requested, (IUnknown *)&frame->iface, args );
        break;
    }
}
