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
    struct event_list name_changed, destroyed_event, navigation_starting, content_loading,
                      navigation_completed, dom_content_loaded, web_message_received,
                      permission_requested, screen_capture_starting, frame_created, worker_created;
};

static inline struct frame_obj *impl_from_ICoreWebView2Frame8( ICoreWebView2Frame8 *iface )
{
    return CONTAINING_RECORD( iface, struct frame_obj, iface );
}

IMPLEMENT_UNKNOWN( frame_obj, ICoreWebView2Frame8,
{
    if (object->registered && object->owner_list) list_remove( &object->entry );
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

static HRESULT STDMETHODCALLTYPE frame_obj_AddHostObjectToScriptWithOrigins( ICoreWebView2Frame8 *iface,
        LPCWSTR name, VARIANT *object, UINT32 origins_count, LPCWSTR *origins )
{
    (void)iface; (void)name; (void)object; (void)origins_count; (void)origins;
    return S_OK;   /* host objects are injected into every frame by the host */
}

static HRESULT STDMETHODCALLTYPE frame_obj_RemoveHostObjectFromScript( ICoreWebView2Frame8 *iface, LPCWSTR name )
{
    (void)iface; (void)name;
    return S_OK;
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
    if (!json) return E_INVALIDARG;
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

BOOL frame_obj_navigation_starting( struct list *frames, UINT32 id, const WCHAR *uri, BOOL user, BOOL redirect )
{
    struct frame_obj *frame;
    ICoreWebView2NavigationStartingEventArgs *args;
    BOOL cancel = FALSE;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (frame->destroyed) return FALSE;
        frame->navigation_id++;
        if ((args = navigation_starting_args_create( uri ? uri : L"", user, redirect, frame->navigation_id,
                                                COREWEBVIEW2_NAVIGATION_KIND_NEW_DOCUMENT )))
        {
            event_invoke( &frame->navigation_starting, (IUnknown *)&frame->iface, (IUnknown *)args );
            cancel = navigation_starting_args_cancel( args );
            ICoreWebView2NavigationStartingEventArgs_Release( args );
        }
        return cancel;
    }
    return FALSE;
}

void frame_obj_content_loading( struct list *frames, UINT32 id )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed && event_has_handlers( &frame->content_loading ))
        {
            ICoreWebView2ContentLoadingEventArgs *args = content_loading_args_create( frame->navigation_id, FALSE );
            if (args)
            {
                event_invoke( &frame->content_loading, (IUnknown *)&frame->iface, (IUnknown *)args );
                ICoreWebView2ContentLoadingEventArgs_Release( args );
            }
        }
        return;
    }
}

void frame_obj_dom_content_loaded( struct list *frames, UINT32 id )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed && event_has_handlers( &frame->dom_content_loaded ))
        {
            ICoreWebView2DOMContentLoadedEventArgs *args = dom_content_loaded_args_create( frame->navigation_id );
            if (args)
            {
                event_invoke( &frame->dom_content_loaded, (IUnknown *)&frame->iface, (IUnknown *)args );
                ICoreWebView2DOMContentLoadedEventArgs_Release( args );
            }
        }
        return;
    }
}

void frame_obj_navigation_completed( struct list *frames, UINT32 id, BOOL success, int status )
{
    struct frame_obj *frame;
    LIST_FOR_EACH_ENTRY( frame, frames, struct frame_obj, entry )
    {
        if (frame->id != id) continue;
        if (!frame->destroyed && event_has_handlers( &frame->navigation_completed ))
        {
            ICoreWebView2NavigationCompletedEventArgs *args = navigation_completed_args_create( success, status,
                                                                                               frame->navigation_id );
            if (args)
            {
                event_invoke( &frame->navigation_completed, (IUnknown *)&frame->iface, (IUnknown *)args );
                ICoreWebView2NavigationCompletedEventArgs_Release( args );
            }
        }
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
