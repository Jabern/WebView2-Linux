/*
 * Web notifications: ICoreWebView2_24 NotificationReceived, ICoreWebView2Notification and
 * its event arguments. wv2host replaces the page's Notification class; notifications the
 * application does not handle go to the desktop's notification service.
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

struct notifications
{
    struct host *host;
    UINT view;
    struct list live;   /* struct notification */
};

struct notification
{
    ICoreWebView2Notification iface;
    LONG ref;
    struct list entry;
    struct notifications *owner;   /* NULL once the WebView is gone */
    char *id;
    WCHAR *body, *language, *tag, *icon, *title, *badge, *image;
    COREWEBVIEW2_TEXT_DIRECTION_KIND direction;
    BOOL renotify, require_interaction, silent;
    double timestamp;
    UINT64 *vibration;
    UINT32 vibration_count;
    struct event_list close_requested;
};

static inline struct notification *impl_from_ICoreWebView2Notification( ICoreWebView2Notification *iface )
{
    return CONTAINING_RECORD( iface, struct notification, iface );
}

IMPLEMENT_UNKNOWN( notification, ICoreWebView2Notification,
{
    list_remove( &object->entry );
    event_list_clear( &object->close_requested );
    free( object->id );
    free( object->body );
    free( object->language );
    free( object->tag );
    free( object->icon );
    free( object->title );
    free( object->badge );
    free( object->image );
    free( object->vibration );
}, &IID_ICoreWebView2Notification )

static HRESULT STDMETHODCALLTYPE notification_add_CloseRequested( ICoreWebView2Notification *iface,
        ICoreWebView2NotificationCloseRequestedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Notification( iface )->close_requested, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE notification_remove_CloseRequested( ICoreWebView2Notification *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Notification( iface )->close_requested, token );
}

static HRESULT report( ICoreWebView2Notification *iface, int kind )
{
    struct notification *n = impl_from_ICoreWebView2Notification( iface );
    struct msg_writer w;
    if (!n->owner) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    msg_start( &w, WV2_NOTIFICATION_REPORT, n->owner->view, 0 );
    msg_add_str( &w, n->id );
    msg_add_int( &w, kind );
    return host_send( n->owner->host, &w );
}

static HRESULT STDMETHODCALLTYPE notification_ReportShown( ICoreWebView2Notification *iface )
{
    return report( iface, 0 );
}

static HRESULT STDMETHODCALLTYPE notification_ReportClicked( ICoreWebView2Notification *iface )
{
    return report( iface, 1 );
}

static HRESULT STDMETHODCALLTYPE notification_ReportClosed( ICoreWebView2Notification *iface )
{
    return report( iface, 2 );
}

#define NOTIFICATION_STRING( name, field ) \
static HRESULT STDMETHODCALLTYPE notification_get_##name( ICoreWebView2Notification *iface, LPWSTR *value ) \
{ \
    if (!value) return E_POINTER; \
    *value = wcsdup_co( impl_from_ICoreWebView2Notification( iface )->field ); \
    return *value ? S_OK : E_OUTOFMEMORY; \
}

NOTIFICATION_STRING( Body, body )
NOTIFICATION_STRING( Language, language )
NOTIFICATION_STRING( Tag, tag )
NOTIFICATION_STRING( IconUri, icon )
NOTIFICATION_STRING( Title, title )
NOTIFICATION_STRING( BadgeUri, badge )
NOTIFICATION_STRING( BodyImageUri, image )

#define NOTIFICATION_BOOL( name, field ) \
static HRESULT STDMETHODCALLTYPE notification_get_##name( ICoreWebView2Notification *iface, BOOL *value ) \
{ \
    if (!value) return E_POINTER; \
    *value = impl_from_ICoreWebView2Notification( iface )->field; \
    return S_OK; \
}

NOTIFICATION_BOOL( ShouldRenotify, renotify )
NOTIFICATION_BOOL( RequiresInteraction, require_interaction )
NOTIFICATION_BOOL( IsSilent, silent )

static HRESULT STDMETHODCALLTYPE notification_get_Direction( ICoreWebView2Notification *iface,
        COREWEBVIEW2_TEXT_DIRECTION_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Notification( iface )->direction;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE notification_get_Timestamp( ICoreWebView2Notification *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Notification( iface )->timestamp;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE notification_GetVibrationPattern( ICoreWebView2Notification *iface, UINT32 *count,
        UINT64 **pattern )
{
    struct notification *n = impl_from_ICoreWebView2Notification( iface );
    if (!count || !pattern) return E_POINTER;
    *count = 0;
    *pattern = NULL;
    if (!n->vibration_count) return S_OK;
    if (!(*pattern = CoTaskMemAlloc( n->vibration_count * sizeof(UINT64) ))) return E_OUTOFMEMORY;
    memcpy( *pattern, n->vibration, n->vibration_count * sizeof(UINT64) );
    *count = n->vibration_count;
    return S_OK;
}

#include "notification_vtbl.h"

/* ICoreWebView2NotificationReceivedEventArgs */

struct notification_args
{
    ICoreWebView2NotificationReceivedEventArgs iface;
    LONG ref;
    WCHAR *origin;
    struct notification *notification;
    BOOL handled;
    struct completion completion;
};

static inline struct notification_args *impl_from_ICoreWebView2NotificationReceivedEventArgs(
        ICoreWebView2NotificationReceivedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct notification_args, iface );
}

IMPLEMENT_UNKNOWN( notification_args, ICoreWebView2NotificationReceivedEventArgs,
{
    free( object->origin );
    ICoreWebView2Notification_Release( &object->notification->iface );
}, &IID_ICoreWebView2NotificationReceivedEventArgs )

static HRESULT STDMETHODCALLTYPE notification_args_get_SenderOrigin( ICoreWebView2NotificationReceivedEventArgs *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2NotificationReceivedEventArgs( iface )->origin );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE notification_args_get_Notification( ICoreWebView2NotificationReceivedEventArgs *iface,
        ICoreWebView2Notification **value )
{
    struct notification_args *args = impl_from_ICoreWebView2NotificationReceivedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = &args->notification->iface;
    ICoreWebView2Notification_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE notification_args_put_Handled( ICoreWebView2NotificationReceivedEventArgs *iface,
        BOOL value )
{
    impl_from_ICoreWebView2NotificationReceivedEventArgs( iface )->handled = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE notification_args_get_Handled( ICoreWebView2NotificationReceivedEventArgs *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NotificationReceivedEventArgs( iface )->handled;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE notification_args_GetDeferral( ICoreWebView2NotificationReceivedEventArgs *iface,
        ICoreWebView2Deferral **value )
{
    struct notification_args *args = impl_from_ICoreWebView2NotificationReceivedEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, value );
}

#include "notification_args_vtbl.h"

static void notification_args_complete( struct completion *completion )
{
    struct notification_args *args = CONTAINING_RECORD( completion, struct notification_args, completion );
    struct notification *n = args->notification;
    struct msg_writer w;

    if (n->owner)
    {
        msg_start( &w, WV2_NOTIFICATION_RESULT, n->owner->view, 0 );
        msg_add_str( &w, n->id );
        msg_add_int( &w, args->handled );
        host_send( n->owner->host, &w );
    }
    ICoreWebView2NotificationReceivedEventArgs_Release( &args->iface );
}

/* The notifications of a WebView */

struct notifications *notifications_create( struct host *host, UINT view )
{
    struct notifications *list = calloc( 1, sizeof(*list) );
    if (!list) return NULL;
    list->host = host;
    list->view = view;
    list_init( &list->live );
    return list;
}

void notifications_destroy( struct notifications *list )
{
    struct notification *n, *next;
    if (!list) return;
    LIST_FOR_EACH_ENTRY_SAFE( n, next, &list->live, struct notification, entry )
    {
        n->owner = NULL;
        list_remove( &n->entry );
        list_init( &n->entry );
    }
    free( list );
}

static UINT32 parse_vibration( const char *text, UINT64 **out )
{
    UINT32 count = 0, i = 0;
    const char *p;
    *out = NULL;
    if (!text || !*text) return 0;
    for (p = text; *p; p++) if (*p == ',') count++;
    count++;
    if (!(*out = calloc( count, sizeof(UINT64) ))) return 0;
    for (p = text; i < count; i++)
    {
        (*out)[i] = _strtoui64( p, NULL, 10 );
        if (!(p = strchr( p, ',' ))) { i++; break; }
        p++;
    }
    return i;
}

/* A page showed a notification (WV2_NOTIFICATION); with no handler or not handled, the host
 * shows it on the desktop */
void notifications_received( struct notifications *list, struct event_list *event, IUnknown *sender,
                             const struct msg *msg )
{
    struct notification *n;
    struct notification_args *args;
    struct msg_writer w;
    char *vibration;
    INT64 silent;

    if (!event_has_handlers( event ) || !(n = calloc( 1, sizeof(*n) )))
    {
        char *id = msg_str( msg, 0 );
        msg_start( &w, WV2_NOTIFICATION_RESULT, list->view, 0 );
        msg_add_str( &w, id ? id : "" );
        msg_add_int( &w, 0 );
        host_send( list->host, &w );
        free( id );
        return;
    }
    n->iface.lpVtbl = &notification_vtbl;
    n->ref = 1;
    n->owner = list;
    event_list_init( &n->close_requested );
    list_add_tail( &list->live, &n->entry );
    n->id = msg_str( msg, 0 );
    n->title = msg_wstr( msg, 2 );
    n->body = msg_wstr( msg, 3 );
    n->direction = msg_int( msg, 4 ) == 1 ? COREWEBVIEW2_TEXT_DIRECTION_KIND_LEFT_TO_RIGHT :
                   msg_int( msg, 4 ) == 2 ? COREWEBVIEW2_TEXT_DIRECTION_KIND_RIGHT_TO_LEFT :
                                            COREWEBVIEW2_TEXT_DIRECTION_KIND_DEFAULT;
    n->language = msg_wstr( msg, 5 );
    n->tag = msg_wstr( msg, 6 );
    n->icon = msg_wstr( msg, 7 );
    n->badge = msg_wstr( msg, 8 );
    n->image = msg_wstr( msg, 9 );
    n->renotify = msg_int( msg, 10 ) != 0;
    n->require_interaction = msg_int( msg, 11 ) != 0;
    silent = msg_int( msg, 12 );
    n->silent = silent == 1;
    if ((vibration = msg_str( msg, 13 )))
    {
        n->timestamp = atof( vibration );
        free( vibration );
    }
    if ((vibration = msg_str( msg, 14 )))
    {
        n->vibration_count = parse_vibration( vibration, &n->vibration );
        free( vibration );
    }

    if (!(args = calloc( 1, sizeof(*args) )) || !n->id || !n->title || !n->body || !n->language || !n->tag ||
        !n->icon || !n->badge || !n->image || !(args->origin = msg_wstr( msg, 1 )))
    {
        if (args) free( args->origin );
        free( args );
        msg_start( &w, WV2_NOTIFICATION_RESULT, list->view, 0 );
        msg_add_str( &w, n->id ? n->id : "" );
        msg_add_int( &w, 0 );
        host_send( list->host, &w );
        ICoreWebView2Notification_Release( &n->iface );
        return;
    }
    args->iface.lpVtbl = &notification_args_vtbl;
    args->ref = 2;   /* one for completion */
    args->notification = n;   /* takes n's reference */
    args->completion.pending = 1;
    args->completion.complete = notification_args_complete;
    event_invoke( event, sender, (IUnknown *)&args->iface );
    completion_done( &args->completion );
}

/* The page closed one of its notifications (WV2_NOTIFICATION_CLOSE) */
void notifications_close_requested( struct notifications *list, const struct msg *msg )
{
    struct notification *n;
    char *id = msg_str( msg, 0 );
    if (!id) return;
    LIST_FOR_EACH_ENTRY( n, &list->live, struct notification, entry )
    {
        if (strcmp( n->id, id )) continue;
        ICoreWebView2Notification_AddRef( &n->iface );
        event_invoke( &n->close_requested, (IUnknown *)&n->iface, NULL );
        ICoreWebView2Notification_Release( &n->iface );
        break;
    }
    free( id );
}
