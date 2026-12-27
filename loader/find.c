/*
 * Find in page: ICoreWebView2Find and ICoreWebView2FindOptions, on top of the browser's
 * own find (CefBrowserHost::Find in wv2host)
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

/* ICoreWebView2FindOptions */

struct find_options
{
    ICoreWebView2FindOptions ICoreWebView2FindOptions_iface;
    LONG ref;
    WCHAR *term;
    BOOL case_sensitive, highlight_all, match_word, suppress_dialog;
};

static inline struct find_options *impl_from_ICoreWebView2FindOptions( ICoreWebView2FindOptions *iface )
{
    return CONTAINING_RECORD( iface, struct find_options, ICoreWebView2FindOptions_iface );
}

IMPLEMENT_UNKNOWN( find_options, ICoreWebView2FindOptions,
{
    free( object->term );
}, &IID_ICoreWebView2FindOptions )

static HRESULT STDMETHODCALLTYPE find_options_get_FindTerm( ICoreWebView2FindOptions *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2FindOptions( iface )->term );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE find_options_put_FindTerm( ICoreWebView2FindOptions *iface, LPCWSTR value )
{
    struct find_options *o = impl_from_ICoreWebView2FindOptions( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( o->term );
    o->term = copy;
    return S_OK;
}

#define FIND_OPTION_BOOL( name, field ) \
static HRESULT STDMETHODCALLTYPE find_options_get_##name( ICoreWebView2FindOptions *iface, BOOL *value ) \
{ \
    if (!value) return E_POINTER; \
    *value = impl_from_ICoreWebView2FindOptions( iface )->field; \
    return S_OK; \
} \
static HRESULT STDMETHODCALLTYPE find_options_put_##name( ICoreWebView2FindOptions *iface, BOOL value ) \
{ \
    impl_from_ICoreWebView2FindOptions( iface )->field = !!value; \
    return S_OK; \
}

FIND_OPTION_BOOL( IsCaseSensitive, case_sensitive )
FIND_OPTION_BOOL( ShouldHighlightAllMatches, highlight_all )
FIND_OPTION_BOOL( ShouldMatchWord, match_word )
FIND_OPTION_BOOL( SuppressDefaultFindDialog, suppress_dialog )

#include "find_options_vtbl.h"

HRESULT find_options_create( ICoreWebView2FindOptions **out )
{
    struct find_options *o;

    if (!out) return E_POINTER;
    if (!(o = calloc( 1, sizeof(*o) ))) return E_OUTOFMEMORY;
    o->ICoreWebView2FindOptions_iface.lpVtbl = &find_options_vtbl;
    o->ref = 1;
    o->highlight_all = TRUE;
    if (!(o->term = wcsdup( L"" )))
    {
        free( o );
        return E_OUTOFMEMORY;
    }
    *out = &o->ICoreWebView2FindOptions_iface;
    return S_OK;
}

/* ICoreWebView2Find */

struct find
{
    ICoreWebView2Find ICoreWebView2Find_iface;
    LONG ref;
    struct host *host;          /* NULL once the WebView is closed */
    UINT view;
    WCHAR *term;                /* of the active find session, NULL if none */
    BOOL case_sensitive;
    BOOL selecting_first;       /* a new search: the browser selects no match until a find next */
    INT32 active_index, match_count;
    ICoreWebView2FindStartCompletedHandler *start_handler;
    struct event_list active_index_changed, match_count_changed;
};

static inline struct find *impl_from_ICoreWebView2Find( ICoreWebView2Find *iface )
{
    return CONTAINING_RECORD( iface, struct find, ICoreWebView2Find_iface );
}

static void find_complete_start( struct find *find, HRESULT hr )
{
    ICoreWebView2FindStartCompletedHandler *handler = find->start_handler;

    if (!handler) return;
    find->start_handler = NULL;
    CALL_APPLICATION( ICoreWebView2FindStartCompletedHandler_Invoke( handler, hr ) );
    ICoreWebView2FindStartCompletedHandler_Release( handler );
}

IMPLEMENT_UNKNOWN( find, ICoreWebView2Find,
{
    if (object->start_handler) ICoreWebView2FindStartCompletedHandler_Release( object->start_handler );
    event_list_clear( &object->active_index_changed );
    event_list_clear( &object->match_count_changed );
    if (object->host) host_release( object->host );
    free( object->term );
}, &IID_ICoreWebView2Find )

static HRESULT STDMETHODCALLTYPE find_get_ActiveMatchIndex( ICoreWebView2Find *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Find( iface )->active_index;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE find_get_MatchCount( ICoreWebView2Find *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Find( iface )->match_count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE find_add_ActiveMatchIndexChanged( ICoreWebView2Find *iface,
        ICoreWebView2FindActiveMatchIndexChangedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Find( iface )->active_index_changed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE find_remove_ActiveMatchIndexChanged( ICoreWebView2Find *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Find( iface )->active_index_changed, token );
}

static HRESULT STDMETHODCALLTYPE find_add_MatchCountChanged( ICoreWebView2Find *iface,
        ICoreWebView2FindMatchCountChangedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Find( iface )->match_count_changed, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE find_remove_MatchCountChanged( ICoreWebView2Find *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Find( iface )->match_count_changed, token );
}

static HRESULT find_send( struct find *find, BOOL forward, BOOL find_next )
{
    struct msg_writer w;

    if (!find->host) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    msg_start( &w, WV2_FIND, find->view, 0 );
    msg_add_wstr( &w, find->term );
    msg_add_int( &w, forward );
    msg_add_int( &w, find->case_sensitive );
    msg_add_int( &w, find_next );
    return host_send( find->host, &w );
}

/* updates the counts, raising the events of those that changed */
static void find_set_results( struct find *find, INT32 count, INT32 index )
{
    BOOL count_changed = count != find->match_count, index_changed = index != find->active_index;

    find->match_count = count;
    find->active_index = index;
    ICoreWebView2Find_AddRef( &find->ICoreWebView2Find_iface );
    if (count_changed) event_invoke( &find->match_count_changed, (IUnknown *)&find->ICoreWebView2Find_iface, NULL );
    if (index_changed) event_invoke( &find->active_index_changed, (IUnknown *)&find->ICoreWebView2Find_iface, NULL );
    ICoreWebView2Find_Release( &find->ICoreWebView2Find_iface );
}

static HRESULT STDMETHODCALLTYPE find_Start( ICoreWebView2Find *iface, ICoreWebView2FindOptions *options,
        ICoreWebView2FindStartCompletedHandler *handler )
{
    struct find *find = impl_from_ICoreWebView2Find( iface );
    WCHAR *term = NULL;
    BOOL case_sensitive = FALSE, match_word = FALSE;
    HRESULT hr;

    TRACE( "find %p, options %p, handler %p\n", find, options, handler );
    if (!options) return E_INVALIDARG;
    if (!find->host) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (FAILED(hr = ICoreWebView2FindOptions_get_FindTerm( options, &term ))) return hr;
    if (!term || !*term)
    {
        CoTaskMemFree( term );
        return E_INVALIDARG;
    }
    ICoreWebView2FindOptions_get_IsCaseSensitive( options, &case_sensitive );
    if (SUCCEEDED(ICoreWebView2FindOptions_get_ShouldMatchWord( options, &match_word )) && match_word)
        FIXME( "whole-word matching is not supported; matching parts of words too\n" );

    /* a new session replaces the one running */
    find_complete_start( find, E_ABORT );
    free( find->term );
    find->term = wcsdup( term );
    CoTaskMemFree( term );
    if (!find->term) return E_OUTOFMEMORY;
    find->case_sensitive = !!case_sensitive;
    if (handler)
    {
        find->start_handler = handler;
        ICoreWebView2FindStartCompletedHandler_AddRef( handler );
    }
    find_set_results( find, 0, -1 );
    find->selecting_first = TRUE;
    if (FAILED(hr = find_send( find, TRUE, FALSE )))
    {
        find->start_handler = NULL;
        if (handler) ICoreWebView2FindStartCompletedHandler_Release( handler );
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE find_FindNext( ICoreWebView2Find *iface )
{
    struct find *find = impl_from_ICoreWebView2Find( iface );

    if (!find->term) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    return find_send( find, TRUE, TRUE );
}

static HRESULT STDMETHODCALLTYPE find_FindPrevious( ICoreWebView2Find *iface )
{
    struct find *find = impl_from_ICoreWebView2Find( iface );

    if (!find->term) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    return find_send( find, FALSE, TRUE );
}

static HRESULT STDMETHODCALLTYPE find_Stop( ICoreWebView2Find *iface )
{
    struct find *find = impl_from_ICoreWebView2Find( iface );
    struct msg_writer w;

    TRACE( "find %p\n", find );
    if (!find->term) return S_OK;
    free( find->term );
    find->term = NULL;
    find_complete_start( find, E_ABORT );
    if (find->host)
    {
        msg_start( &w, WV2_STOP_FIND, find->view, 0 );
        msg_add_int( &w, 1 );
        host_send( find->host, &w );
    }
    find_set_results( find, -1, -1 );
    return S_OK;
}

#include "find_vtbl.h"

struct find *find_create( struct host *host, UINT view )
{
    struct find *find;

    if (!(find = calloc( 1, sizeof(*find) ))) return NULL;
    find->ICoreWebView2Find_iface.lpVtbl = &find_vtbl;
    find->ref = 1;
    find->host = host;
    host_add_ref( host );
    find->view = view;
    find->active_index = -1;
    find->match_count = -1;
    event_list_init( &find->active_index_changed );
    event_list_init( &find->match_count_changed );
    return find;
}

ICoreWebView2Find *find_iface( struct find *find )
{
    return &find->ICoreWebView2Find_iface;
}

/* WV2_FIND_RESULT */
void find_handle_result( struct find *find, INT32 count, INT32 ordinal, BOOL final_update )
{
    if (!find->term) return;   /* stopped meanwhile */
    if (find->selecting_first)
    {
        /* as with Edge, a new search makes its first match the active one */
        if (!final_update) return;
        find->selecting_first = FALSE;
        if (count > 0 && ordinal <= 0 && SUCCEEDED(find_send( find, TRUE, TRUE ))) return;
    }
    find_set_results( find, count, ordinal > 0 ? ordinal : -1 );
    if (final_update) find_complete_start( find, S_OK );
}

/* the WebView is closing: the object stays valid for those holding it, without a browser */
void find_detach( struct find *find )
{
    find_complete_start( find, E_ABORT );
    if (find->host) host_release( find->host );
    find->host = NULL;
    free( find->term );
    find->term = NULL;
    ICoreWebView2Find_Release( &find->ICoreWebView2Find_iface );
}
