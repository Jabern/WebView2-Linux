/*
 * Dedicated workers: ICoreWebView2DedicatedWorker and DedicatedWorkerCreated of
 * ICoreWebView2_29, ICoreWebView2Frame8 and the worker itself. The browser host follows
 * workers through DevTools sessions attached to them.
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

struct worker
{
    ICoreWebView2DedicatedWorker iface;
    LONG ref;
    struct list entry;
    UINT32 id, frame;
    WCHAR *url;
    struct host *host;               /* NULL once the worker is gone */
    UINT32 view;
    ICoreWebView2Settings *settings;
    struct event_list created, destroying, message;
};

static inline struct worker *impl_from_ICoreWebView2DedicatedWorker( ICoreWebView2DedicatedWorker *iface )
{
    return CONTAINING_RECORD( iface, struct worker, iface );
}

IMPLEMENT_UNKNOWN( worker, ICoreWebView2DedicatedWorker,
{
    event_list_clear( &object->created );
    event_list_clear( &object->destroying );
    event_list_clear( &object->message );
    free( object->url );
}, &IID_ICoreWebView2DedicatedWorker )

static HRESULT STDMETHODCALLTYPE worker_get_ScriptUri( ICoreWebView2DedicatedWorker *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2DedicatedWorker( iface )->url );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE worker_add_DedicatedWorkerCreated( ICoreWebView2DedicatedWorker *iface,
        ICoreWebView2DedicatedWorkerDedicatedWorkerCreatedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2DedicatedWorker( iface )->created, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE worker_remove_DedicatedWorkerCreated( ICoreWebView2DedicatedWorker *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2DedicatedWorker( iface )->created, token );
}

static HRESULT STDMETHODCALLTYPE worker_add_Destroying( ICoreWebView2DedicatedWorker *iface,
        ICoreWebView2DedicatedWorkerDestroyingEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2DedicatedWorker( iface )->destroying, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE worker_remove_Destroying( ICoreWebView2DedicatedWorker *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2DedicatedWorker( iface )->destroying, token );
}

static HRESULT STDMETHODCALLTYPE worker_add_WebMessageReceived( ICoreWebView2DedicatedWorker *iface,
        ICoreWebView2DedicatedWorkerWebMessageReceivedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2DedicatedWorker( iface )->message, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE worker_remove_WebMessageReceived( ICoreWebView2DedicatedWorker *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2DedicatedWorker( iface )->message, token );
}

static HRESULT STDMETHODCALLTYPE worker_PostWebMessageAsJson( ICoreWebView2DedicatedWorker *iface, LPCWSTR json )
{
    struct worker *worker = impl_from_ICoreWebView2DedicatedWorker( iface );
    struct msg_writer w;

    if (!json_valid_w( json )) return E_INVALIDARG;
    /* a message to a worker that is gone, or with web messages off, is discarded */
    if (!worker->host || !settings_web_messages( worker->settings )) return S_OK;
    msg_start( &w, WV2_WORKER_POST, worker->view, 0 );
    msg_add_int( &w, worker->id );
    msg_add_wstr( &w, json );
    return host_send( worker->host, &w );
}

static HRESULT STDMETHODCALLTYPE worker_PostWebMessageAsString( ICoreWebView2DedicatedWorker *iface, LPCWSTR str )
{
    WCHAR *json;
    HRESULT hr;

    if (!str) return E_INVALIDARG;
    if (!(json = quote_wstr_json( str ))) return E_OUTOFMEMORY;
    hr = worker_PostWebMessageAsJson( iface, json );
    free( json );
    return hr;
}

#include "worker_vtbl.h"

/* DedicatedWorkerCreated */

struct worker_args
{
    ICoreWebView2DedicatedWorkerCreatedEventArgs iface;
    LONG ref;
    ICoreWebView2DedicatedWorker *worker;
    WCHAR *frame_name, *frame_source;
};

static inline struct worker_args *impl_from_ICoreWebView2DedicatedWorkerCreatedEventArgs(
        ICoreWebView2DedicatedWorkerCreatedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct worker_args, iface );
}

IMPLEMENT_UNKNOWN( worker_args, ICoreWebView2DedicatedWorkerCreatedEventArgs,
{
    ICoreWebView2DedicatedWorker_Release( object->worker );
    free( object->frame_name );
    free( object->frame_source );
}, &IID_ICoreWebView2DedicatedWorkerCreatedEventArgs )

static HRESULT STDMETHODCALLTYPE worker_args_get_OriginalSourceFrameInfo(
        ICoreWebView2DedicatedWorkerCreatedEventArgs *iface, ICoreWebView2FrameInfo **value )
{
    struct worker_args *args = impl_from_ICoreWebView2DedicatedWorkerCreatedEventArgs( iface );
    if (!value) return E_POINTER;
    return frame_info_create( args->frame_name, args->frame_source, value );
}

static HRESULT STDMETHODCALLTYPE worker_args_get_Worker( ICoreWebView2DedicatedWorkerCreatedEventArgs *iface,
        ICoreWebView2DedicatedWorker **value )
{
    struct worker_args *args = impl_from_ICoreWebView2DedicatedWorkerCreatedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = args->worker;
    ICoreWebView2DedicatedWorker_AddRef( *value );
    return S_OK;
}

#include "worker_args_vtbl.h"

static struct worker *worker_find( struct list *workers, UINT32 id )
{
    struct worker *worker;
    LIST_FOR_EACH_ENTRY( worker, workers, struct worker, entry )
        if (worker->id == id) return worker;
    return NULL;
}

/* WV2_WORKER_CREATED: worker id, script URL, frame id, parent worker id, frame URL. A worker
 * from the main frame is reported on the WebView, one from an iframe on that frame, and one
 * from a worker on that worker. */
void workers_created( struct list *workers, struct host *host, UINT32 view, ICoreWebView2Settings *settings,
                      struct list *frames, struct event_list *webview_event, IUnknown *sender,
                      const struct msg *msg )
{
    UINT32 frame = (UINT32)msg_int( msg, 2 ), parent_id = (UINT32)msg_int( msg, 3 );
    struct worker *worker, *parent = parent_id ? worker_find( workers, parent_id ) : NULL;
    struct worker_args *args;
    const WCHAR *name = frame ? frame_obj_name( frames, frame ) : NULL;

    if (!(worker = calloc( 1, sizeof(*worker) ))) return;
    worker->iface.lpVtbl = &worker_vtbl;
    worker->ref = 1;   /* the list's */
    worker->id = (UINT32)msg_int( msg, 0 );
    worker->frame = frame;
    worker->host = host;
    worker->view = view;
    worker->settings = settings;
    event_list_init( &worker->created );
    event_list_init( &worker->destroying );
    event_list_init( &worker->message );
    if (!(worker->url = msg_wstr( msg, 1 )))
    {
        free( worker );
        return;
    }
    list_add_tail( workers, &worker->entry );

    if (!(args = calloc( 1, sizeof(*args) ))) return;
    args->iface.lpVtbl = &worker_args_vtbl;
    args->ref = 1;
    ICoreWebView2DedicatedWorker_AddRef( args->worker = &worker->iface );
    args->frame_name = wcsdup( name ? name : L"" );
    args->frame_source = msg_wstr( msg, 4 );
    if (args->frame_name && args->frame_source)
    {
        if (parent) event_invoke( &parent->created, (IUnknown *)&parent->iface, (IUnknown *)&args->iface );
        else if (frame) frame_obj_dedicated_worker_created( frames, frame, (IUnknown *)&args->iface );
        else event_invoke( webview_event, sender, (IUnknown *)&args->iface );
    }
    ICoreWebView2DedicatedWorkerCreatedEventArgs_Release( &args->iface );
}

static void worker_destroy( struct worker *worker )
{
    list_remove( &worker->entry );
    worker->host = NULL;
    worker->settings = NULL;
    event_invoke( &worker->destroying, (IUnknown *)&worker->iface, NULL );
    ICoreWebView2DedicatedWorker_Release( &worker->iface );
}

BOOL workers_destroyed( struct list *workers, UINT32 id )
{
    struct worker *worker = worker_find( workers, id );
    if (!worker) return FALSE;
    worker_destroy( worker );
    return TRUE;
}

BOOL workers_message( struct list *workers, const struct msg *msg )
{
    struct worker *worker = worker_find( workers, (UINT32)msg_int( msg, 0 ) );
    ICoreWebView2WebMessageReceivedEventArgs *args;
    WCHAR *json;

    if (!worker) return FALSE;
    if (!settings_web_messages( worker->settings ) || !(json = msg_wstr( msg, 1 ))) return TRUE;
    if ((args = web_message_args_create( worker->url, json )))
    {
        ICoreWebView2DedicatedWorker_AddRef( &worker->iface );
        event_invoke( &worker->message, (IUnknown *)&worker->iface, (IUnknown *)args );
        ICoreWebView2DedicatedWorker_Release( &worker->iface );
        ICoreWebView2WebMessageReceivedEventArgs_Release( args );
    }
    free( json );
    return TRUE;
}

/* the WebView closed: every worker is gone */
void workers_clear( struct list *workers )
{
    while (!list_empty( workers ))
        worker_destroy( LIST_ENTRY( list_head( workers ), struct worker, entry ) );
}
