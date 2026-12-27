/*
 * Service and shared workers of a profile (ICoreWebView2Profile9): the service worker
 * manager, registrations and workers, and the shared worker manager. The browser host
 * finds them through DevTools target discovery and the ServiceWorker domain.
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

struct sw_manager
{
    ICoreWebView2ServiceWorkerManager iface;
    LONG ref;
    struct profile_workers *pw;
};

struct shared_manager
{
    ICoreWebView2SharedWorkerManager iface;
    LONG ref;
    struct profile_workers *pw;
};

struct profile_workers
{
    struct host *host;
    UINT32 view;
    UINT watch;
    BOOL ready;                         /* the registrations that were there are all known */
    IUnknown *profile;                  /* not a reference: the profile owns this */
    struct list registrations, service_workers, shared_workers, list_requests;
    struct event_list registered, shared_created;
    struct sw_manager *sw_manager;
    struct shared_manager *shared_manager;
};

struct sw_registration
{
    ICoreWebView2ServiceWorkerRegistration iface;
    LONG ref;
    struct list entry;
    struct profile_workers *pw;         /* NULL once unregistered */
    WCHAR *id, *scope, *origin, *active_version;
    struct event_list activated, unregistering;
};

struct service_worker
{
    ICoreWebView2ServiceWorker iface;
    LONG ref;
    struct list entry;
    struct host *host;                  /* NULL once it is gone */
    UINT32 view, id;
    WCHAR *url, *registration, *version;
    struct event_list destroying, message;
};

struct shared_worker
{
    ICoreWebView2SharedWorker iface;
    LONG ref;
    struct list entry;
    UINT32 id;
    WCHAR *url, *origin;
    struct event_list destroying;
};

struct list_request
{
    struct list entry;
    UINT32 req;
    WCHAR *scope;
    ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler *handler;
};

/* "https://example.com/", as the API documents origins */
static WCHAR *origin_slash( const WCHAR *url )
{
    WCHAR *origin = url_origin( url ), *ret;
    size_t len;
    if (!origin) return NULL;
    len = wcslen( origin );
    if ((ret = realloc( origin, (len + 2) * sizeof(WCHAR) ))) { ret[len] = '/'; ret[len + 1] = 0; }
    else free( origin );
    return ret;
}

static void profile_workers_watch( struct profile_workers *pw, UINT flags )
{
    struct msg_writer w;
    if (!pw->host || (pw->watch & flags) == flags) return;
    pw->watch |= flags;
    msg_start( &w, WV2_SW_WATCH, pw->view, 0 );
    msg_add_int( &w, pw->watch );
    host_send( pw->host, &w );
}

/* Service worker */

static inline struct service_worker *impl_from_ICoreWebView2ServiceWorker( ICoreWebView2ServiceWorker *iface )
{
    return CONTAINING_RECORD( iface, struct service_worker, iface );
}

IMPLEMENT_UNKNOWN( service_worker, ICoreWebView2ServiceWorker,
{
    event_list_clear( &object->destroying );
    event_list_clear( &object->message );
    free( object->url );
    free( object->registration );
    free( object->version );
}, &IID_ICoreWebView2ServiceWorker )

static HRESULT STDMETHODCALLTYPE service_worker_get_ScriptUri( ICoreWebView2ServiceWorker *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ServiceWorker( iface )->url );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE service_worker_add_Destroying( ICoreWebView2ServiceWorker *iface,
        ICoreWebView2ServiceWorkerDestroyingEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2ServiceWorker( iface )->destroying, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE service_worker_remove_Destroying( ICoreWebView2ServiceWorker *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2ServiceWorker( iface )->destroying, token );
}

static HRESULT STDMETHODCALLTYPE service_worker_add_WebMessageReceived( ICoreWebView2ServiceWorker *iface,
        ICoreWebView2ServiceWorkerWebMessageReceivedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2ServiceWorker( iface )->message, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE service_worker_remove_WebMessageReceived( ICoreWebView2ServiceWorker *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2ServiceWorker( iface )->message, token );
}

static HRESULT STDMETHODCALLTYPE service_worker_PostWebMessageAsJson( ICoreWebView2ServiceWorker *iface, LPCWSTR json )
{
    struct service_worker *worker = impl_from_ICoreWebView2ServiceWorker( iface );
    struct msg_writer w;

    if (!json_valid_w( json )) return E_INVALIDARG;
    if (!worker->host) return S_OK;   /* discarded, as for a worker that is gone */
    msg_start( &w, WV2_WORKER_POST, worker->view, 0 );
    msg_add_int( &w, worker->id );
    msg_add_wstr( &w, json );
    return host_send( worker->host, &w );
}

static HRESULT STDMETHODCALLTYPE service_worker_PostWebMessageAsString( ICoreWebView2ServiceWorker *iface, LPCWSTR str )
{
    WCHAR *json;
    HRESULT hr;

    if (!str) return E_INVALIDARG;
    if (!(json = quote_wstr_json( str ))) return E_OUTOFMEMORY;
    hr = service_worker_PostWebMessageAsJson( iface, json );
    free( json );
    return hr;
}

#include "service_worker_vtbl.h"

/* the running worker of a registration's active version */
static struct service_worker *active_worker( struct profile_workers *pw, struct sw_registration *reg )
{
    struct service_worker *worker;
    if (!pw || !reg->active_version) return NULL;
    LIST_FOR_EACH_ENTRY( worker, &pw->service_workers, struct service_worker, entry )
        if (worker->version && !wcscmp( worker->version, reg->active_version )) return worker;
    return NULL;
}

/* Registration */

static inline struct sw_registration *impl_from_ICoreWebView2ServiceWorkerRegistration(
        ICoreWebView2ServiceWorkerRegistration *iface )
{
    return CONTAINING_RECORD( iface, struct sw_registration, iface );
}

IMPLEMENT_UNKNOWN( sw_registration, ICoreWebView2ServiceWorkerRegistration,
{
    event_list_clear( &object->activated );
    event_list_clear( &object->unregistering );
    free( object->id );
    free( object->scope );
    free( object->origin );
    free( object->active_version );
}, &IID_ICoreWebView2ServiceWorkerRegistration )

static HRESULT STDMETHODCALLTYPE sw_registration_get_ActiveServiceWorker( ICoreWebView2ServiceWorkerRegistration *iface,
        ICoreWebView2ServiceWorker **value )
{
    struct sw_registration *reg = impl_from_ICoreWebView2ServiceWorkerRegistration( iface );
    struct service_worker *worker;
    if (!value) return E_POINTER;
    *value = NULL;
    if ((worker = active_worker( reg->pw, reg )))
    {
        *value = &worker->iface;
        ICoreWebView2ServiceWorker_AddRef( *value );
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sw_registration_get_Origin( ICoreWebView2ServiceWorkerRegistration *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ServiceWorkerRegistration( iface )->origin );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE sw_registration_get_ScopeUri( ICoreWebView2ServiceWorkerRegistration *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ServiceWorkerRegistration( iface )->scope );
    return *value ? S_OK : E_OUTOFMEMORY;
}

/* storage is not partitioned by the top-level site */
static HRESULT STDMETHODCALLTYPE sw_registration_get_TopLevelOrigin( ICoreWebView2ServiceWorkerRegistration *iface,
        LPWSTR *value )
{
    return sw_registration_get_Origin( iface, value );
}

static HRESULT STDMETHODCALLTYPE sw_registration_add_ServiceWorkerActivated( ICoreWebView2ServiceWorkerRegistration *iface,
        ICoreWebView2ServiceWorkerActivatedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2ServiceWorkerRegistration( iface )->activated, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE sw_registration_remove_ServiceWorkerActivated(
        ICoreWebView2ServiceWorkerRegistration *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2ServiceWorkerRegistration( iface )->activated, token );
}

static HRESULT STDMETHODCALLTYPE sw_registration_add_Unregistering( ICoreWebView2ServiceWorkerRegistration *iface,
        ICoreWebView2ServiceWorkerRegistrationUnregisteringEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2ServiceWorkerRegistration( iface )->unregistering, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE sw_registration_remove_Unregistering( ICoreWebView2ServiceWorkerRegistration *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2ServiceWorkerRegistration( iface )->unregistering, token );
}

#include "sw_registration_vtbl.h"

/* Shared worker */

static inline struct shared_worker *impl_from_ICoreWebView2SharedWorker( ICoreWebView2SharedWorker *iface )
{
    return CONTAINING_RECORD( iface, struct shared_worker, iface );
}

IMPLEMENT_UNKNOWN( shared_worker, ICoreWebView2SharedWorker,
{
    event_list_clear( &object->destroying );
    free( object->url );
    free( object->origin );
}, &IID_ICoreWebView2SharedWorker )

static HRESULT STDMETHODCALLTYPE shared_worker_get_Origin( ICoreWebView2SharedWorker *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2SharedWorker( iface )->origin );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE shared_worker_get_ScriptUri( ICoreWebView2SharedWorker *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2SharedWorker( iface )->url );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE shared_worker_get_TopLevelOrigin( ICoreWebView2SharedWorker *iface, LPWSTR *value )
{
    return shared_worker_get_Origin( iface, value );
}

static HRESULT STDMETHODCALLTYPE shared_worker_add_Destroying( ICoreWebView2SharedWorker *iface,
        ICoreWebView2SharedWorkerDestroyingEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2SharedWorker( iface )->destroying, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE shared_worker_remove_Destroying( ICoreWebView2SharedWorker *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2SharedWorker( iface )->destroying, token );
}

#include "shared_worker_vtbl.h"

/* Collections and event arguments: one object holding interface pointers */

struct holder
{
    union
    {
        ICoreWebView2ServiceWorkerRegistrationCollectionView registrations;
        ICoreWebView2SharedWorkerCollectionView shared;
        ICoreWebView2ServiceWorkerRegisteredEventArgs registered;
        ICoreWebView2ServiceWorkerActivatedEventArgs activated;
        ICoreWebView2SharedWorkerCreatedEventArgs created;
    } u;
    LONG ref;
    const IID *iid;
    IUnknown **items;
    UINT32 count;
};

static HRESULT STDMETHODCALLTYPE holder_QueryInterface( IUnknown *iface, REFIID iid, void **out )
{
    struct holder *holder = (struct holder *)iface;
    if (!out) return E_POINTER;
    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, holder->iid ))
    {
        IUnknown_AddRef( iface );
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE holder_AddRef( IUnknown *iface )
{
    return InterlockedIncrement( &((struct holder *)iface)->ref );
}

static ULONG STDMETHODCALLTYPE holder_Release( IUnknown *iface )
{
    struct holder *holder = (struct holder *)iface;
    ULONG ref = InterlockedDecrement( &holder->ref );
    UINT32 i;
    if (!ref)
    {
        for (i = 0; i < holder->count; i++) if (holder->items[i]) IUnknown_Release( holder->items[i] );
        free( holder->items );
        free( holder );
    }
    return ref;
}

static HRESULT STDMETHODCALLTYPE holder_get_Count( IUnknown *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = ((struct holder *)iface)->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE holder_GetValueAtIndex( IUnknown *iface, UINT32 index, IUnknown **value )
{
    struct holder *holder = (struct holder *)iface;
    if (!value) return E_POINTER;
    if (index >= holder->count) return E_INVALIDARG;
    *value = holder->items[index];
    IUnknown_AddRef( *value );
    return S_OK;
}

/* the one item of event arguments; NULL stays NULL */
static HRESULT STDMETHODCALLTYPE holder_get_Item( IUnknown *iface, IUnknown **value )
{
    struct holder *holder = (struct holder *)iface;
    if (!value) return E_POINTER;
    *value = holder->count ? holder->items[0] : NULL;
    if (*value) IUnknown_AddRef( *value );
    return S_OK;
}

static const struct
{
    void *QueryInterface, *AddRef, *Release, *first, *second;
}
collection_vtbl = { holder_QueryInterface, holder_AddRef, holder_Release, holder_get_Count, holder_GetValueAtIndex },
args_vtbl = { holder_QueryInterface, holder_AddRef, holder_Release, holder_get_Item, NULL };

static struct holder *holder_create( const IID *iid, BOOL collection, UINT32 capacity )
{
    struct holder *holder = calloc( 1, sizeof(*holder) );
    if (!holder) return NULL;
    if (capacity && !(holder->items = calloc( capacity, sizeof(*holder->items) )))
    {
        free( holder );
        return NULL;
    }
    holder->u.registrations.lpVtbl = (void *)(collection ? &collection_vtbl : &args_vtbl);
    holder->ref = 1;
    holder->iid = iid;
    return holder;
}

static void holder_add( struct holder *holder, IUnknown *item )
{
    if (item) IUnknown_AddRef( item );
    holder->items[holder->count++] = item;
}

/* raises an event whose arguments hold one object */
static void raise_with( struct event_list *list, IUnknown *sender, const IID *iid, IUnknown *item )
{
    struct holder *args;
    if (!event_has_handlers( list ) || !(args = holder_create( iid, FALSE, 1 ))) return;
    holder_add( args, item );
    event_invoke( list, sender, (IUnknown *)&args->u );
    holder_Release( (IUnknown *)&args->u );
}

/* Service worker manager */

static inline struct sw_manager *impl_from_ICoreWebView2ServiceWorkerManager( ICoreWebView2ServiceWorkerManager *iface )
{
    return CONTAINING_RECORD( iface, struct sw_manager, iface );
}

IMPLEMENT_UNKNOWN( sw_manager, ICoreWebView2ServiceWorkerManager, {}, &IID_ICoreWebView2ServiceWorkerManager )

static HRESULT STDMETHODCALLTYPE sw_manager_add_ServiceWorkerRegistered( ICoreWebView2ServiceWorkerManager *iface,
        ICoreWebView2ServiceWorkerRegisteredEventHandler *handler, EventRegistrationToken *token )
{
    struct sw_manager *manager = impl_from_ICoreWebView2ServiceWorkerManager( iface );
    if (!manager->pw) return E_UNEXPECTED;
    return event_add( &manager->pw->registered, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE sw_manager_remove_ServiceWorkerRegistered( ICoreWebView2ServiceWorkerManager *iface,
        EventRegistrationToken token )
{
    struct sw_manager *manager = impl_from_ICoreWebView2ServiceWorkerManager( iface );
    if (!manager->pw) return S_OK;
    return event_remove( &manager->pw->registered, token );
}

static HRESULT list_registrations( struct profile_workers *pw, const WCHAR *scope,
        ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler *handler )
{
    struct list_request *request;
    struct msg_writer w;
    HRESULT hr;

    if (!handler) return E_POINTER;
    if (!pw || !pw->host) return E_UNEXPECTED;
    if (!(request = calloc( 1, sizeof(*request) ))) return E_OUTOFMEMORY;
    if (scope && !(request->scope = wcsdup( scope )))
    {
        free( request );
        return E_OUTOFMEMORY;
    }
    request->req = host_new_request( pw->host );
    ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler_AddRef( request->handler = handler );
    list_add_tail( &pw->list_requests, &request->entry );
    msg_start( &w, WV2_SW_LIST, pw->view, request->req );
    if (FAILED(hr = host_send( pw->host, &w )))
    {
        list_remove( &request->entry );
        ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler_Release( handler );
        free( request->scope );
        free( request );
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE sw_manager_GetServiceWorkerRegistrations( ICoreWebView2ServiceWorkerManager *iface,
        ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler *handler )
{
    return list_registrations( impl_from_ICoreWebView2ServiceWorkerManager( iface )->pw, NULL, handler );
}

static HRESULT STDMETHODCALLTYPE sw_manager_GetServiceWorkerRegistrationsForScope(
        ICoreWebView2ServiceWorkerManager *iface, LPCWSTR scope,
        ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler *handler )
{
    if (!scope) return E_INVALIDARG;
    return list_registrations( impl_from_ICoreWebView2ServiceWorkerManager( iface )->pw, scope, handler );
}

#include "sw_manager_vtbl.h"

/* Shared worker manager */

static inline struct shared_manager *impl_from_ICoreWebView2SharedWorkerManager( ICoreWebView2SharedWorkerManager *iface )
{
    return CONTAINING_RECORD( iface, struct shared_manager, iface );
}

IMPLEMENT_UNKNOWN( shared_manager, ICoreWebView2SharedWorkerManager, {}, &IID_ICoreWebView2SharedWorkerManager )

static HRESULT STDMETHODCALLTYPE shared_manager_add_SharedWorkerCreated( ICoreWebView2SharedWorkerManager *iface,
        ICoreWebView2SharedWorkerCreatedEventHandler *handler, EventRegistrationToken *token )
{
    struct shared_manager *manager = impl_from_ICoreWebView2SharedWorkerManager( iface );
    if (!manager->pw) return E_UNEXPECTED;
    return event_add( &manager->pw->shared_created, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE shared_manager_remove_SharedWorkerCreated( ICoreWebView2SharedWorkerManager *iface,
        EventRegistrationToken token )
{
    struct shared_manager *manager = impl_from_ICoreWebView2SharedWorkerManager( iface );
    if (!manager->pw) return S_OK;
    return event_remove( &manager->pw->shared_created, token );
}

static HRESULT STDMETHODCALLTYPE shared_manager_GetSharedWorkers( ICoreWebView2SharedWorkerManager *iface,
        ICoreWebView2GetSharedWorkersCompletedHandler *handler )
{
    struct shared_manager *manager = impl_from_ICoreWebView2SharedWorkerManager( iface );
    struct shared_worker *worker;
    struct holder *result;

    if (!handler) return E_POINTER;
    if (!manager->pw) return E_UNEXPECTED;
    if (!(result = holder_create( &IID_ICoreWebView2SharedWorkerCollectionView, TRUE,
                                  list_count( &manager->pw->shared_workers ) )))
        return E_OUTOFMEMORY;
    LIST_FOR_EACH_ENTRY( worker, &manager->pw->shared_workers, struct shared_worker, entry )
        holder_add( result, (IUnknown *)&worker->iface );
    CALL_APPLICATION( ICoreWebView2GetSharedWorkersCompletedHandler_Invoke( handler, S_OK, &result->u.shared ) );
    holder_Release( (IUnknown *)&result->u );
    return S_OK;
}

#include "shared_manager_vtbl.h"

/* The profile's side */

struct profile_workers *profile_workers_create( struct host *host, UINT32 view, IUnknown *profile )
{
    struct profile_workers *pw = calloc( 1, sizeof(*pw) );
    if (!pw) return NULL;
    pw->host = host;
    pw->view = view;
    pw->profile = profile;
    list_init( &pw->registrations );
    list_init( &pw->service_workers );
    list_init( &pw->shared_workers );
    list_init( &pw->list_requests );
    event_list_init( &pw->registered );
    event_list_init( &pw->shared_created );
    return pw;
}

void profile_workers_set_script_apis( struct profile_workers *pw, BOOL enabled )
{
    if (enabled) profile_workers_watch( pw, 1 | 4 );
}

HRESULT profile_workers_sw_manager( struct profile_workers *pw, ICoreWebView2ServiceWorkerManager **out )
{
    if (!out) return E_POINTER;
    if (!pw->sw_manager)
    {
        if (!(pw->sw_manager = calloc( 1, sizeof(*pw->sw_manager) ))) return E_OUTOFMEMORY;
        pw->sw_manager->iface.lpVtbl = &sw_manager_vtbl;
        pw->sw_manager->ref = 1;   /* pw's */
        pw->sw_manager->pw = pw;
    }
    profile_workers_watch( pw, 1 );
    *out = &pw->sw_manager->iface;
    ICoreWebView2ServiceWorkerManager_AddRef( *out );
    return S_OK;
}

HRESULT profile_workers_shared_manager( struct profile_workers *pw, ICoreWebView2SharedWorkerManager **out )
{
    if (!out) return E_POINTER;
    if (!pw->shared_manager)
    {
        if (!(pw->shared_manager = calloc( 1, sizeof(*pw->shared_manager) ))) return E_OUTOFMEMORY;
        pw->shared_manager->iface.lpVtbl = &shared_manager_vtbl;
        pw->shared_manager->ref = 1;
        pw->shared_manager->pw = pw;
    }
    profile_workers_watch( pw, 2 );
    *out = &pw->shared_manager->iface;
    ICoreWebView2SharedWorkerManager_AddRef( *out );
    return S_OK;
}

static struct sw_registration *find_registration( struct profile_workers *pw, const WCHAR *id )
{
    struct sw_registration *reg;
    LIST_FOR_EACH_ENTRY( reg, &pw->registrations, struct sw_registration, entry )
        if (!wcscmp( reg->id, id )) return reg;
    return NULL;
}

static void registration_remove( struct sw_registration *reg )
{
    list_remove( &reg->entry );
    event_invoke( &reg->unregistering, (IUnknown *)&reg->iface, NULL );
    reg->pw = NULL;
    ICoreWebView2ServiceWorkerRegistration_Release( &reg->iface );
}

static void registration_message( struct profile_workers *pw, const struct msg *msg )
{
    WCHAR *id = msg_wstr( msg, 0 ), *scope = msg_wstr( msg, 1 );
    struct sw_registration *reg;

    if (!id || !scope) goto done;
    reg = find_registration( pw, id );
    if (msg_int( msg, 2 ))   /* deleted */
    {
        if (reg) registration_remove( reg );
        goto done;
    }
    if (reg)
    {
        free( reg->scope );
        reg->scope = scope;
        scope = NULL;
        goto done;
    }
    if (!(reg = calloc( 1, sizeof(*reg) ))) goto done;
    reg->iface.lpVtbl = &sw_registration_vtbl;
    reg->ref = 1;   /* the list's */
    reg->pw = pw;
    reg->id = id;
    reg->scope = scope;
    reg->origin = origin_slash( scope );
    id = scope = NULL;
    event_list_init( &reg->activated );
    event_list_init( &reg->unregistering );
    list_add_tail( &pw->registrations, &reg->entry );
    /* the registrations there before the manager was asked for are not new */
    if (pw->ready && pw->sw_manager)
        raise_with( &pw->registered, (IUnknown *)&pw->sw_manager->iface,
                    &IID_ICoreWebView2ServiceWorkerRegisteredEventArgs, (IUnknown *)&reg->iface );
done:
    free( id );
    free( scope );
}

static void version_message( struct profile_workers *pw, const struct msg *msg )
{
    WCHAR *reg_id = msg_wstr( msg, 0 ), *version = msg_wstr( msg, 1 ), *status = msg_wstr( msg, 3 );
    UINT32 worker_id = (UINT32)msg_int( msg, 5 );
    struct sw_registration *reg;
    struct service_worker *worker;

    if (!reg_id || !version || !status) goto done;
    if (worker_id)
    {
        LIST_FOR_EACH_ENTRY( worker, &pw->service_workers, struct service_worker, entry )
        {
            if (worker->id != worker_id) continue;
            if (!worker->version) { worker->version = wcsdup( version ); worker->registration = wcsdup( reg_id ); }
            break;
        }
    }
    if (!(reg = find_registration( pw, reg_id ))) goto done;
    if (!wcscmp( status, L"activated" ))
    {
        if (reg->active_version && !wcscmp( reg->active_version, version )) goto done;
        free( reg->active_version );
        reg->active_version = version;
        version = NULL;
        ICoreWebView2ServiceWorkerRegistration_AddRef( &reg->iface );
        worker = active_worker( pw, reg );
        raise_with( &reg->activated, (IUnknown *)&reg->iface, &IID_ICoreWebView2ServiceWorkerActivatedEventArgs,
                    worker ? (IUnknown *)&worker->iface : NULL );
        ICoreWebView2ServiceWorkerRegistration_Release( &reg->iface );
    }
    else if (!wcscmp( status, L"redundant" ) && reg->active_version && !wcscmp( reg->active_version, version ))
    {
        free( reg->active_version );
        reg->active_version = NULL;
    }
done:
    free( reg_id );
    free( version );
    free( status );
}

static void sw_worker_message( struct profile_workers *pw, const struct msg *msg )
{
    struct service_worker *worker = calloc( 1, sizeof(*worker) );
    WCHAR *reg, *version;

    if (!worker) return;
    worker->iface.lpVtbl = &service_worker_vtbl;
    worker->ref = 1;
    worker->host = pw->host;
    worker->view = pw->view;
    worker->id = (UINT32)msg_int( msg, 0 );
    if (!(worker->url = msg_wstr( msg, 1 )))
    {
        free( worker );
        return;
    }
    reg = msg_wstr( msg, 2 );
    version = msg_wstr( msg, 3 );
    if (reg && *reg && version && *version) { worker->registration = reg; worker->version = version; }
    else { free( reg ); free( version ); }
    event_list_init( &worker->destroying );
    event_list_init( &worker->message );
    list_add_tail( &pw->service_workers, &worker->entry );
}

static void shared_worker_message( struct profile_workers *pw, const struct msg *msg )
{
    struct shared_worker *worker = calloc( 1, sizeof(*worker) );

    if (!worker) return;
    worker->iface.lpVtbl = &shared_worker_vtbl;
    worker->ref = 1;
    worker->id = (UINT32)msg_int( msg, 0 );
    if (!(worker->url = msg_wstr( msg, 1 )) || !(worker->origin = origin_slash( worker->url )))
    {
        free( worker->url );
        free( worker );
        return;
    }
    event_list_init( &worker->destroying );
    list_add_tail( &pw->shared_workers, &worker->entry );
    if (pw->shared_manager)
        raise_with( &pw->shared_created, (IUnknown *)&pw->shared_manager->iface,
                    &IID_ICoreWebView2SharedWorkerCreatedEventArgs, (IUnknown *)&worker->iface );
}

static void list_result( struct profile_workers *pw, const struct msg *msg )
{
    struct list_request *request;
    struct sw_registration *reg;
    struct holder *result;

    pw->ready = TRUE;
    LIST_FOR_EACH_ENTRY( request, &pw->list_requests, struct list_request, entry )
    {
        if (request->req != msg->req) continue;
        list_remove( &request->entry );
        if ((result = holder_create( &IID_ICoreWebView2ServiceWorkerRegistrationCollectionView, TRUE,
                                     list_count( &pw->registrations ) )))
        {
            LIST_FOR_EACH_ENTRY( reg, &pw->registrations, struct sw_registration, entry )
                if (!request->scope || !wcscmp( request->scope, reg->scope )) holder_add( result, (IUnknown *)&reg->iface );
            ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler_Invoke( request->handler, S_OK,
                                                                               &result->u.registrations );
            holder_Release( (IUnknown *)&result->u );
        }
        else ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler_Invoke( request->handler, E_OUTOFMEMORY, NULL );
        ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler_Release( request->handler );
        free( request->scope );
        free( request );
        break;
    }
}

static BOOL worker_gone( struct profile_workers *pw, UINT32 id )
{
    struct service_worker *sw;
    struct shared_worker *shared;

    LIST_FOR_EACH_ENTRY( sw, &pw->service_workers, struct service_worker, entry )
    {
        if (sw->id != id) continue;
        list_remove( &sw->entry );
        sw->host = NULL;
        event_invoke( &sw->destroying, (IUnknown *)&sw->iface, NULL );
        ICoreWebView2ServiceWorker_Release( &sw->iface );
        return TRUE;
    }
    LIST_FOR_EACH_ENTRY( shared, &pw->shared_workers, struct shared_worker, entry )
    {
        if (shared->id != id) continue;
        list_remove( &shared->entry );
        event_invoke( &shared->destroying, (IUnknown *)&shared->iface, NULL );
        ICoreWebView2SharedWorker_Release( &shared->iface );
        return TRUE;
    }
    return FALSE;
}

static BOOL worker_web_message( struct profile_workers *pw, const struct msg *msg )
{
    UINT32 id = (UINT32)msg_int( msg, 0 );
    ICoreWebView2WebMessageReceivedEventArgs *args;
    struct service_worker *sw;
    WCHAR *json;

    LIST_FOR_EACH_ENTRY( sw, &pw->service_workers, struct service_worker, entry )
    {
        if (sw->id != id) continue;
        if (!(json = msg_wstr( msg, 1 ))) return TRUE;
        if ((args = web_message_args_create( sw->url, json )))
        {
            ICoreWebView2ServiceWorker_AddRef( &sw->iface );
            event_invoke( &sw->message, (IUnknown *)&sw->iface, (IUnknown *)args );
            ICoreWebView2ServiceWorker_Release( &sw->iface );
            ICoreWebView2WebMessageReceivedEventArgs_Release( args );
        }
        free( json );
        return TRUE;
    }
    return FALSE;
}

BOOL profile_workers_message( struct profile_workers *pw, const struct msg *msg )
{
    if (!pw) return FALSE;
    switch (msg->type)
    {
    case WV2_SW_REGISTRATION: registration_message( pw, msg ); return TRUE;
    case WV2_SW_VERSION: version_message( pw, msg ); return TRUE;
    case WV2_SW_WORKER: sw_worker_message( pw, msg ); return TRUE;
    case WV2_SHARED_WORKER: shared_worker_message( pw, msg ); return TRUE;
    case WV2_SW_LIST_RESULT: list_result( pw, msg ); return TRUE;
    case WV2_WORKER_DESTROYED: return worker_gone( pw, (UINT32)msg_int( msg, 0 ) );
    case WV2_WORKER_MESSAGE: return worker_web_message( pw, msg );
    }
    return FALSE;
}

/* the browser process is gone: lists asked of it fail */
void profile_workers_fail_pending( struct profile_workers *pw )
{
    struct list_request *request, *next;

    if (!pw) return;
    LIST_FOR_EACH_ENTRY_SAFE( request, next, &pw->list_requests, struct list_request, entry )
    {
        list_remove( &request->entry );
        CALL_APPLICATION( ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler_Invoke( request->handler,
                HRESULT_FROM_WIN32( ERROR_INVALID_STATE ), NULL ) );
        ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler_Release( request->handler );
        free( request->scope );
        free( request );
    }
}

/* the profile is going away: everything it found is gone */
void profile_workers_destroy( struct profile_workers *pw )
{
    struct list_request *request, *next;

    if (!pw) return;
    while (!list_empty( &pw->service_workers ))
        worker_gone( pw, LIST_ENTRY( list_head( &pw->service_workers ), struct service_worker, entry )->id );
    while (!list_empty( &pw->shared_workers ))
        worker_gone( pw, LIST_ENTRY( list_head( &pw->shared_workers ), struct shared_worker, entry )->id );
    while (!list_empty( &pw->registrations ))
        registration_remove( LIST_ENTRY( list_head( &pw->registrations ), struct sw_registration, entry ) );
    LIST_FOR_EACH_ENTRY_SAFE( request, next, &pw->list_requests, struct list_request, entry )
    {
        CALL_APPLICATION( ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler_Invoke( request->handler, E_ABORT, NULL ) );
        ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler_Release( request->handler );
        free( request->scope );
        free( request );
    }
    event_list_clear( &pw->registered );
    event_list_clear( &pw->shared_created );
    if (pw->sw_manager)
    {
        pw->sw_manager->pw = NULL;
        ICoreWebView2ServiceWorkerManager_Release( &pw->sw_manager->iface );
    }
    if (pw->shared_manager)
    {
        pw->shared_manager->pw = NULL;
        ICoreWebView2SharedWorkerManager_Release( &pw->shared_manager->iface );
    }
    free( pw );
}
