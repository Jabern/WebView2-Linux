/*
 * Additional WebView2 helper objects: script results/exceptions, process
 * info collections, controller options, print settings and pointer info.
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


/* ScriptException */

struct script_exception
{
    ICoreWebView2ScriptException ICoreWebView2ScriptException_iface;
    LONG ref;
    UINT32 line, column;
    WCHAR *name, *message, *json;
};

static inline struct script_exception *impl_from_ICoreWebView2ScriptException(
        ICoreWebView2ScriptException *iface )
{
    return CONTAINING_RECORD( iface, struct script_exception, ICoreWebView2ScriptException_iface );
}

IMPLEMENT_UNKNOWN( script_exception, ICoreWebView2ScriptException,
{
    free( object->name );
    free( object->message );
    free( object->json );
}, &IID_ICoreWebView2ScriptException )

static HRESULT STDMETHODCALLTYPE script_exception_get_LineNumber( ICoreWebView2ScriptException *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ScriptException( iface )->line;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE script_exception_get_ColumnNumber( ICoreWebView2ScriptException *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ScriptException( iface )->column;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE script_exception_get_Name( ICoreWebView2ScriptException *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ScriptException( iface )->name );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE script_exception_get_Message( ICoreWebView2ScriptException *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ScriptException( iface )->message );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE script_exception_get_ToJson( ICoreWebView2ScriptException *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ScriptException( iface )->json );
    return *value ? S_OK : E_OUTOFMEMORY;
}

#include "extra_script_exception_vtbl.h"

static ICoreWebView2ScriptException *script_exception_create( const WCHAR *message, const WCHAR *name,
        UINT32 line, UINT32 column, const WCHAR *json )
{
    struct script_exception *e;
    WCHAR *escaped = NULL, *p;
    const WCHAR *s;
    size_t n, jn;

    if (!(e = calloc( 1, sizeof(*e) ))) return NULL;
    e->ICoreWebView2ScriptException_iface.lpVtbl = &script_exception_vtbl;
    e->ref = 1;
    e->line = line;
    e->column = column;
    e->name = wcsdup( name && *name ? name : L"Error" );
    e->message = wcsdup( message ? message : L"" );
    if (!e->name || !e->message) { ICoreWebView2ScriptException_Release( &e->ICoreWebView2ScriptException_iface ); return NULL; }
    if (json && *json)
    {
        if (!(e->json = wcsdup( json ))) { ICoreWebView2ScriptException_Release( &e->ICoreWebView2ScriptException_iface ); return NULL; }
        return &e->ICoreWebView2ScriptException_iface;
    }
    /* Build a small JSON object; escape the message string. */
    n = wcslen( e->message );
    if (!(escaped = malloc( (n * 6 + 1) * sizeof(WCHAR) ))) { ICoreWebView2ScriptException_Release( &e->ICoreWebView2ScriptException_iface ); return NULL; }
    for (p = escaped, s = e->message; *s; s++)
    {
        if (*s == '"' || *s == '\\') { *p++ = '\\'; *p++ = *s; }
        else if (*s < 0x20) p += swprintf( p, 7, L"\\u%04x", *s );
        else *p++ = *s;
    }
    *p = 0;
    jn = wcslen( L"{\"name\":\"\",\"message\":\"\"}" ) + wcslen( e->name ) + wcslen( escaped ) + 1;
    e->json = malloc( jn * sizeof(WCHAR) );
    if (e->json) swprintf( e->json, jn, L"{\"name\":\"%ls\",\"message\":\"%ls\"}", e->name, escaped );
    free( escaped );
    if (!e->json) { ICoreWebView2ScriptException_Release( &e->ICoreWebView2ScriptException_iface ); return NULL; }
    return &e->ICoreWebView2ScriptException_iface;
}

/* ExecuteScriptResult */

struct script_result
{
    ICoreWebView2ExecuteScriptResult ICoreWebView2ExecuteScriptResult_iface;
    LONG ref;
    BOOL succeeded;
    WCHAR *json;
    ICoreWebView2ScriptException *exception;
};

static inline struct script_result *impl_from_ICoreWebView2ExecuteScriptResult(
        ICoreWebView2ExecuteScriptResult *iface )
{
    return CONTAINING_RECORD( iface, struct script_result, ICoreWebView2ExecuteScriptResult_iface );
}

IMPLEMENT_UNKNOWN( script_result, ICoreWebView2ExecuteScriptResult,
{
    free( object->json );
    if (object->exception) ICoreWebView2ScriptException_Release( object->exception );
}, &IID_ICoreWebView2ExecuteScriptResult )

static HRESULT STDMETHODCALLTYPE script_result_get_Succeeded( ICoreWebView2ExecuteScriptResult *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ExecuteScriptResult( iface )->succeeded;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE script_result_get_ResultAsJson( ICoreWebView2ExecuteScriptResult *iface, LPWSTR *value )
{
    struct script_result *r = impl_from_ICoreWebView2ExecuteScriptResult( iface );
    if (!value) return E_POINTER;
    *value = wcsdup_co( r->succeeded && r->json ? r->json : L"null" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE script_result_TryGetResultAsString( ICoreWebView2ExecuteScriptResult *iface,
        LPWSTR *result, BOOL *value )
{
    struct script_result *r = impl_from_ICoreWebView2ExecuteScriptResult( iface );
    const WCHAR *s;
    WCHAR *p;

    if (!result || !value) return E_POINTER;
    *result = NULL;
    *value = FALSE;
    if (!r->succeeded || !r->json || r->json[0] != '"') goto empty;
    if (!(*result = CoTaskMemAlloc( (wcslen( r->json ) + 1) * sizeof(WCHAR) ))) return E_OUTOFMEMORY;
    for (s = r->json + 1, p = *result; *s && *s != '"'; s++)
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
    *value = TRUE;
    return S_OK;

empty:
    if (!(*result = wcsdup_co( L"" ))) return E_OUTOFMEMORY;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE script_result_get_Exception( ICoreWebView2ExecuteScriptResult *iface,
        ICoreWebView2ScriptException **exception )
{
    struct script_result *r = impl_from_ICoreWebView2ExecuteScriptResult( iface );
    if (!exception) return E_POINTER;
    if ((*exception = r->exception)) ICoreWebView2ScriptException_AddRef( *exception );
    return S_OK;
}

#include "extra_script_result_vtbl.h"

HRESULT execute_script_result_create_ex( BOOL succeeded, const WCHAR *json, const WCHAR *error,
                                         const WCHAR *name, UINT32 line, UINT32 column,
                                         const WCHAR *details_json,
                                         ICoreWebView2ExecuteScriptResult **out )
{
    struct script_result *r;
    if (!out) return E_POINTER;
    if (!(r = calloc( 1, sizeof(*r) ))) return E_OUTOFMEMORY;
    r->ICoreWebView2ExecuteScriptResult_iface.lpVtbl = &script_result_vtbl;
    r->ref = 1;
    r->succeeded = succeeded;
    if (json && !(r->json = wcsdup( json ))) { ICoreWebView2ExecuteScriptResult_Release( &r->ICoreWebView2ExecuteScriptResult_iface ); return E_OUTOFMEMORY; }
    if (!succeeded)
    {
        r->exception = script_exception_create( error, name, line, column, details_json );
        if (!r->exception) { ICoreWebView2ExecuteScriptResult_Release( &r->ICoreWebView2ExecuteScriptResult_iface ); return E_OUTOFMEMORY; }
    }
    *out = &r->ICoreWebView2ExecuteScriptResult_iface;
    return S_OK;
}

HRESULT execute_script_result_create( BOOL succeeded, const WCHAR *json, const WCHAR *error,
                                      ICoreWebView2ExecuteScriptResult **out )
{
    return execute_script_result_create_ex( succeeded, json, error, NULL, 0, 0, NULL, out );
}

/* FrameInfo and collection */

struct frame_info
{
    ICoreWebView2FrameInfo2 ICoreWebView2FrameInfo2_iface;
    LONG ref;
    WCHAR *name, *source;
    ICoreWebView2FrameInfo *parent;
    UINT32 frame_id;
    COREWEBVIEW2_FRAME_KIND frame_kind;
};

static inline struct frame_info *impl_from_ICoreWebView2FrameInfo2( ICoreWebView2FrameInfo2 *iface )
{
    return CONTAINING_RECORD( iface, struct frame_info, ICoreWebView2FrameInfo2_iface );
}

IMPLEMENT_UNKNOWN( frame_info, ICoreWebView2FrameInfo2,
{
    free( object->name );
    free( object->source );
    if (object->parent) ICoreWebView2FrameInfo_Release( object->parent );
}, &IID_ICoreWebView2FrameInfo, &IID_ICoreWebView2FrameInfo2 )

static HRESULT STDMETHODCALLTYPE frame_info_get_Name( ICoreWebView2FrameInfo2 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2FrameInfo2( iface )->name );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE frame_info_get_Source( ICoreWebView2FrameInfo2 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2FrameInfo2( iface )->source );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE frame_info_get_ParentFrameInfo( ICoreWebView2FrameInfo2 *iface,
        ICoreWebView2FrameInfo **frame_info )
{
    struct frame_info *info = impl_from_ICoreWebView2FrameInfo2( iface );
    if (!frame_info) return E_POINTER;
    *frame_info = info->parent;
    if (*frame_info) ICoreWebView2FrameInfo_AddRef( *frame_info );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE frame_info_get_FrameId( ICoreWebView2FrameInfo2 *iface, UINT32 *id )
{
    if (!id) return E_POINTER;
    *id = impl_from_ICoreWebView2FrameInfo2( iface )->frame_id;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE frame_info_get_FrameKind( ICoreWebView2FrameInfo2 *iface,
        COREWEBVIEW2_FRAME_KIND *kind )
{
    if (!kind) return E_POINTER;
    *kind = impl_from_ICoreWebView2FrameInfo2( iface )->frame_kind;
    return S_OK;
}

#include "extra_frame_info_vtbl.h"

HRESULT frame_info_create( const WCHAR *name, const WCHAR *source, ICoreWebView2FrameInfo **out )
{
    struct frame_info *f;
    if (!out) return E_POINTER;
    if (!(f = calloc( 1, sizeof(*f) ))) return E_OUTOFMEMORY;
    f->ICoreWebView2FrameInfo2_iface.lpVtbl = &frame_info_vtbl;
    f->ref = 1;
    f->name = wcsdup( name ? name : L"" );
    f->source = wcsdup( source ? source : L"" );
    f->frame_kind = COREWEBVIEW2_FRAME_KIND_MAIN_FRAME;
    if (!f->name || !f->source) { ICoreWebView2FrameInfo2_Release( &f->ICoreWebView2FrameInfo2_iface ); return E_OUTOFMEMORY; }
    *out = (ICoreWebView2FrameInfo *)&f->ICoreWebView2FrameInfo2_iface;
    return S_OK;
}

struct frame_iter
{
    ICoreWebView2FrameInfoCollectionIterator ICoreWebView2FrameInfoCollectionIterator_iface;
    LONG ref;
    ICoreWebView2FrameInfo **items;
    UINT count, pos;
    BOOL valid;
};

struct frame_coll
{
    ICoreWebView2FrameInfoCollection ICoreWebView2FrameInfoCollection_iface;
    LONG ref;
    ICoreWebView2FrameInfo **items;
    UINT count;
};

static inline struct frame_coll *impl_from_ICoreWebView2FrameInfoCollection( ICoreWebView2FrameInfoCollection *iface )
{
    return CONTAINING_RECORD( iface, struct frame_coll, ICoreWebView2FrameInfoCollection_iface );
}

static inline struct frame_iter *impl_from_ICoreWebView2FrameInfoCollectionIterator(
        ICoreWebView2FrameInfoCollectionIterator *iface )
{
    return CONTAINING_RECORD( iface, struct frame_iter, ICoreWebView2FrameInfoCollectionIterator_iface );
}

IMPLEMENT_UNKNOWN( frame_iter, ICoreWebView2FrameInfoCollectionIterator,
{
    UINT i;
    for (i = 0; i < object->count; i++) ICoreWebView2FrameInfo_Release( object->items[i] );
    free( object->items );
},
                   &IID_ICoreWebView2FrameInfoCollectionIterator )

static HRESULT STDMETHODCALLTYPE frame_iter_get_HasCurrent( ICoreWebView2FrameInfoCollectionIterator *iface, BOOL *has )
{
    struct frame_iter *it = impl_from_ICoreWebView2FrameInfoCollectionIterator( iface );
    if (!has) return E_POINTER;
    *has = it->pos < it->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE frame_iter_GetCurrent( ICoreWebView2FrameInfoCollectionIterator *iface,
        ICoreWebView2FrameInfo **frame )
{
    struct frame_iter *it = impl_from_ICoreWebView2FrameInfoCollectionIterator( iface );
    if (!frame) return E_POINTER;
    *frame = NULL;
    if (it->pos >= it->count) return HRESULT_FROM_WIN32( ERROR_NOT_FOUND );
    *frame = it->items[it->pos];
    ICoreWebView2FrameInfo_AddRef( *frame );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE frame_iter_MoveNext( ICoreWebView2FrameInfoCollectionIterator *iface, BOOL *has )
{
    struct frame_iter *it = impl_from_ICoreWebView2FrameInfoCollectionIterator( iface );
    if (it->pos < it->count) it->pos++;
    if (has) *has = it->pos < it->count;
    return S_OK;
}

#include "extra_frame_iter_vtbl.h"

IMPLEMENT_UNKNOWN( frame_coll, ICoreWebView2FrameInfoCollection,
{
    UINT i;
    for (i = 0; i < object->count; i++) ICoreWebView2FrameInfo_Release( object->items[i] );
    free( object->items );
}, &IID_ICoreWebView2FrameInfoCollection )

static HRESULT STDMETHODCALLTYPE frame_coll_GetIterator( ICoreWebView2FrameInfoCollection *iface,
        ICoreWebView2FrameInfoCollectionIterator **iterator )
{
    struct frame_coll *c = impl_from_ICoreWebView2FrameInfoCollection( iface );
    struct frame_iter *it;
    if (!iterator) return E_POINTER;
    if (!(it = calloc( 1, sizeof(*it) ))) return E_OUTOFMEMORY;
    it->ICoreWebView2FrameInfoCollectionIterator_iface.lpVtbl = &frame_iter_vtbl;
    it->ref = 1;
    it->count = c->count;
    if (c->count && (it->items = malloc( c->count * sizeof(*it->items) )))
    {
        memcpy( it->items, c->items, c->count * sizeof(*it->items) );
        for (UINT i = 0; i < c->count; i++) ICoreWebView2FrameInfo_AddRef( it->items[i] );
    }
    else if (c->count) { free( it ); return E_OUTOFMEMORY; }
    *iterator = &it->ICoreWebView2FrameInfoCollectionIterator_iface;
    return S_OK;
}

#include "extra_frame_coll_vtbl.h"

HRESULT frame_info_collection_create_empty( ICoreWebView2FrameInfoCollection **out )
{
    struct frame_coll *c;
    if (!out) return E_POINTER;
    if (!(c = calloc( 1, sizeof(*c) ))) return E_OUTOFMEMORY;
    c->ICoreWebView2FrameInfoCollection_iface.lpVtbl = &frame_coll_vtbl;
    c->ref = 1;
    *out = &c->ICoreWebView2FrameInfoCollection_iface;
    return S_OK;
}

/* iframes named in a message: name and address of each, from a field on */
HRESULT frame_info_collection_create( const struct msg *msg, UINT first, ICoreWebView2FrameInfoCollection **out )
{
    struct frame_coll *c;
    UINT i;
    HRESULT hr;

    if (FAILED(hr = frame_info_collection_create_empty( out ))) return hr;
    c = impl_from_ICoreWebView2FrameInfoCollection( *out );
    if (msg->count <= first + 1) return S_OK;
    if (!(c->items = calloc( (msg->count - first) / 2, sizeof(*c->items) ))) return S_OK;
    for (i = first; i + 1 < msg->count; i += 2)
    {
        WCHAR *name = msg_wstr( msg, i ), *url = msg_wstr( msg, i + 1 );
        if (SUCCEEDED(frame_info_create( name, url, &c->items[c->count] )))
        {
            impl_from_ICoreWebView2FrameInfo2( (ICoreWebView2FrameInfo2 *)c->items[c->count] )->frame_kind =
                    COREWEBVIEW2_FRAME_KIND_IFRAME;
            c->count++;
        }
        free( name );
        free( url );
    }
    return S_OK;
}

/* ProcessInfo */

struct process_info
{
    ICoreWebView2ProcessInfo ICoreWebView2ProcessInfo_iface;
    LONG ref;
    INT32 pid;
    COREWEBVIEW2_PROCESS_KIND kind;
};

static inline struct process_info *impl_from_ICoreWebView2ProcessInfo( ICoreWebView2ProcessInfo *iface )
{
    return CONTAINING_RECORD( iface, struct process_info, ICoreWebView2ProcessInfo_iface );
}

IMPLEMENT_UNKNOWN( process_info, ICoreWebView2ProcessInfo, {}, &IID_ICoreWebView2ProcessInfo )

static HRESULT STDMETHODCALLTYPE process_info_get_ProcessId( ICoreWebView2ProcessInfo *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ProcessInfo( iface )->pid;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE process_info_get_Kind( ICoreWebView2ProcessInfo *iface,
        COREWEBVIEW2_PROCESS_KIND *kind )
{
    if (!kind) return E_POINTER;
    *kind = impl_from_ICoreWebView2ProcessInfo( iface )->kind;
    return S_OK;
}

#include "extra_process_info_vtbl.h"

static ICoreWebView2ProcessInfo *process_info_create( INT32 pid, COREWEBVIEW2_PROCESS_KIND kind )
{
    struct process_info *p = calloc( 1, sizeof(*p) );
    if (!p) return NULL;
    p->ICoreWebView2ProcessInfo_iface.lpVtbl = &process_info_vtbl;
    p->ref = 1; p->pid = pid; p->kind = kind;
    return &p->ICoreWebView2ProcessInfo_iface;
}

struct process_coll
{
    ICoreWebView2ProcessInfoCollection ICoreWebView2ProcessInfoCollection_iface;
    LONG ref;
    ICoreWebView2ProcessInfo **items;
    UINT count;
};

static inline struct process_coll *impl_from_ICoreWebView2ProcessInfoCollection(
        ICoreWebView2ProcessInfoCollection *iface )
{
    return CONTAINING_RECORD( iface, struct process_coll, ICoreWebView2ProcessInfoCollection_iface );
}

IMPLEMENT_UNKNOWN( process_coll, ICoreWebView2ProcessInfoCollection,
{
    UINT i;
    for (i = 0; i < object->count; i++) ICoreWebView2ProcessInfo_Release( object->items[i] );
    free( object->items );
}, &IID_ICoreWebView2ProcessInfoCollection )

static HRESULT STDMETHODCALLTYPE process_coll_get_Count( ICoreWebView2ProcessInfoCollection *iface, UINT *count )
{
    if (!count) return E_POINTER;
    *count = impl_from_ICoreWebView2ProcessInfoCollection( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE process_coll_GetValueAtIndex( ICoreWebView2ProcessInfoCollection *iface,
        UINT32 index, ICoreWebView2ProcessInfo **info )
{
    struct process_coll *c = impl_from_ICoreWebView2ProcessInfoCollection( iface );
    if (!info) return E_POINTER;
    *info = NULL;
    if (index >= c->count) return E_BOUNDS;
    *info = c->items[index];
    ICoreWebView2ProcessInfo_AddRef( *info );
    return S_OK;
}

#include "extra_process_coll_vtbl.h"

struct process_ext
{
    ICoreWebView2ProcessExtendedInfo ICoreWebView2ProcessExtendedInfo_iface;
    LONG ref;
    ICoreWebView2ProcessInfo *info;
};

static inline struct process_ext *impl_from_ICoreWebView2ProcessExtendedInfo(
        ICoreWebView2ProcessExtendedInfo *iface )
{
    return CONTAINING_RECORD( iface, struct process_ext, ICoreWebView2ProcessExtendedInfo_iface );
}

IMPLEMENT_UNKNOWN( process_ext, ICoreWebView2ProcessExtendedInfo,
{
    if (object->info) ICoreWebView2ProcessInfo_Release( object->info );
}, &IID_ICoreWebView2ProcessExtendedInfo )

static HRESULT STDMETHODCALLTYPE process_ext_get_ProcessInfo( ICoreWebView2ProcessExtendedInfo *iface,
        ICoreWebView2ProcessInfo **info )
{
    struct process_ext *p = impl_from_ICoreWebView2ProcessExtendedInfo( iface );
    if (!info) return E_POINTER;
    *info = p->info;
    if (*info) ICoreWebView2ProcessInfo_AddRef( *info );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE process_ext_get_AssociatedFrameInfos( ICoreWebView2ProcessExtendedInfo *iface,
        ICoreWebView2FrameInfoCollection **frames )
{
    (void)iface;
    return frame_info_collection_create_empty( frames );
}

#include "extra_process_ext_vtbl.h"

struct process_ext_coll
{
    ICoreWebView2ProcessExtendedInfoCollection ICoreWebView2ProcessExtendedInfoCollection_iface;
    LONG ref;
    ICoreWebView2ProcessExtendedInfo **items;
    UINT count;
};

static inline struct process_ext_coll *impl_from_ICoreWebView2ProcessExtendedInfoCollection(
        ICoreWebView2ProcessExtendedInfoCollection *iface )
{
    return CONTAINING_RECORD( iface, struct process_ext_coll, ICoreWebView2ProcessExtendedInfoCollection_iface );
}

IMPLEMENT_UNKNOWN( process_ext_coll, ICoreWebView2ProcessExtendedInfoCollection,
{
    UINT i;
    for (i = 0; i < object->count; i++) ICoreWebView2ProcessExtendedInfo_Release( object->items[i] );
    free( object->items );
}, &IID_ICoreWebView2ProcessExtendedInfoCollection )

static HRESULT STDMETHODCALLTYPE process_ext_coll_get_Count( ICoreWebView2ProcessExtendedInfoCollection *iface, UINT *count )
{
    if (!count) return E_POINTER;
    *count = impl_from_ICoreWebView2ProcessExtendedInfoCollection( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE process_ext_coll_GetValueAtIndex( ICoreWebView2ProcessExtendedInfoCollection *iface,
        UINT32 index, ICoreWebView2ProcessExtendedInfo **info )
{
    struct process_ext_coll *c = impl_from_ICoreWebView2ProcessExtendedInfoCollection( iface );
    if (!info) return E_POINTER;
    *info = NULL;
    if (index >= c->count) return E_BOUNDS;
    *info = c->items[index];
    ICoreWebView2ProcessExtendedInfo_AddRef( *info );
    return S_OK;
}

#include "extra_process_ext_coll_vtbl.h"

HRESULT process_infos_create( DWORD pid, void **out )
{
    struct process_coll *c;
    ICoreWebView2ProcessInfo *pi;
    if (!out) return E_POINTER;
    if (!(c = calloc( 1, sizeof(*c) ))) return E_OUTOFMEMORY;
    c->ICoreWebView2ProcessInfoCollection_iface.lpVtbl = &process_coll_vtbl;
    c->ref = 1;
    if ((pi = process_info_create( (INT32)pid, COREWEBVIEW2_PROCESS_KIND_BROWSER )))
    {
        if ((c->items = malloc( sizeof(*c->items) )))
        {
            c->items[0] = pi;
            c->count = 1;
        }
        else { ICoreWebView2ProcessInfo_Release( pi ); }
    }
    *out = &c->ICoreWebView2ProcessInfoCollection_iface;
    return S_OK;
}

HRESULT process_extended_infos_create( DWORD pid, void **out )
{
    struct process_ext_coll *c;
    struct process_ext *e;
    if (!out) return E_POINTER;
    if (!(c = calloc( 1, sizeof(*c) ))) return E_OUTOFMEMORY;
    c->ICoreWebView2ProcessExtendedInfoCollection_iface.lpVtbl = &process_ext_coll_vtbl;
    c->ref = 1;
    if (!(e = calloc( 1, sizeof(*e) ))) { free( c ); return E_OUTOFMEMORY; }
    e->ICoreWebView2ProcessExtendedInfo_iface.lpVtbl = &process_ext_vtbl;
    e->ref = 1;
    e->info = process_info_create( (INT32)pid, COREWEBVIEW2_PROCESS_KIND_BROWSER );
    if (!e->info || !(c->items = malloc( sizeof(*c->items) )))
    {
        if (e->info) ICoreWebView2ProcessInfo_Release( e->info );
        free( e ); free( c ); return E_OUTOFMEMORY;
    }
    c->items[0] = &e->ICoreWebView2ProcessExtendedInfo_iface;
    c->count = 1;
    *out = &c->ICoreWebView2ProcessExtendedInfoCollection_iface;
    return S_OK;
}


/* ControllerOptions */

struct controller_options
{
    ICoreWebView2ControllerOptions4 ICoreWebView2ControllerOptions4_iface;
    LONG ref;
    WCHAR *profile_name, *script_locale;
    BOOL in_private;
    COREWEBVIEW2_COLOR background;
    BOOL allow_host_input_processing;
};

static inline struct controller_options *impl_from_ICoreWebView2ControllerOptions4(
        ICoreWebView2ControllerOptions4 *iface )
{
    return CONTAINING_RECORD( iface, struct controller_options, ICoreWebView2ControllerOptions4_iface );
}

IMPLEMENT_UNKNOWN( controller_options, ICoreWebView2ControllerOptions4,
{
    free( object->profile_name );
    free( object->script_locale );
}, &IID_ICoreWebView2ControllerOptions, &IID_ICoreWebView2ControllerOptions2,
   &IID_ICoreWebView2ControllerOptions3, &IID_ICoreWebView2ControllerOptions4 )

static HRESULT STDMETHODCALLTYPE controller_options_get_ProfileName( ICoreWebView2ControllerOptions4 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ControllerOptions4( iface )->profile_name );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE controller_options_put_ProfileName( ICoreWebView2ControllerOptions4 *iface, LPCWSTR value )
{
    struct controller_options *o = impl_from_ICoreWebView2ControllerOptions4( iface );
    WCHAR *copy = value ? wcsdup( value ) : wcsdup( L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( o->profile_name ); o->profile_name = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_options_get_IsInPrivateModeEnabled( ICoreWebView2ControllerOptions4 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ControllerOptions4( iface )->in_private;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_options_put_IsInPrivateModeEnabled( ICoreWebView2ControllerOptions4 *iface, BOOL value )
{
    impl_from_ICoreWebView2ControllerOptions4( iface )->in_private = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_options_get_ScriptLocale( ICoreWebView2ControllerOptions4 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ControllerOptions4( iface )->script_locale );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE controller_options_put_ScriptLocale( ICoreWebView2ControllerOptions4 *iface, LPCWSTR value )
{
    struct controller_options *o = impl_from_ICoreWebView2ControllerOptions4( iface );
    WCHAR *copy = value ? wcsdup( value ) : wcsdup( L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( o->script_locale ); o->script_locale = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_options_get_DefaultBackgroundColor( ICoreWebView2ControllerOptions4 *iface,
        COREWEBVIEW2_COLOR *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ControllerOptions4( iface )->background;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_options_put_DefaultBackgroundColor( ICoreWebView2ControllerOptions4 *iface,
        COREWEBVIEW2_COLOR value )
{
    /* like the controller's DefaultBackgroundColor, only opaque or fully transparent */
    if (value.A != 0 && value.A != 255) return E_INVALIDARG;
    impl_from_ICoreWebView2ControllerOptions4( iface )->background = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_options_get_AllowHostInputProcessing( ICoreWebView2ControllerOptions4 *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ControllerOptions4( iface )->allow_host_input_processing;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE controller_options_put_AllowHostInputProcessing( ICoreWebView2ControllerOptions4 *iface,
        BOOL value )
{
    impl_from_ICoreWebView2ControllerOptions4( iface )->allow_host_input_processing = !!value;
    return S_OK;
}

#include "extra_controller_options_vtbl.h"

HRESULT controller_options_create( ICoreWebView2ControllerOptions **out )
{
    struct controller_options *o;
    if (!out) return E_POINTER;
    if (!(o = calloc( 1, sizeof(*o) ))) return E_OUTOFMEMORY;
    o->ICoreWebView2ControllerOptions4_iface.lpVtbl = &controller_options_vtbl;
    o->ref = 1;
    o->profile_name = wcsdup( L"Default" );
    o->script_locale = wcsdup( L"" );
    o->background = controller_default_background();
    if (!o->profile_name || !o->script_locale) { ICoreWebView2ControllerOptions4_Release( &o->ICoreWebView2ControllerOptions4_iface ); return E_OUTOFMEMORY; }
    *out = (ICoreWebView2ControllerOptions *)&o->ICoreWebView2ControllerOptions4_iface;
    return S_OK;
}


/* PointerInfo */

struct pointer_info
{
    ICoreWebView2PointerInfo ICoreWebView2PointerInfo_iface;
    LONG ref;
    DWORD PointerKind;
    UINT32 PointerId;
    UINT32 FrameId;
    UINT32 PointerFlags;
    RECT PointerDeviceRect;
    RECT DisplayRect;
    POINT PixelLocation;
    POINT HimetricLocation;
    POINT PixelLocationRaw;
    POINT HimetricLocationRaw;
    DWORD Time;
    UINT32 HistoryCount;
    INT32 InputData;
    DWORD KeyStates;
    UINT64 PerformanceCount;
    INT32 ButtonChangeKind;
    UINT32 PenFlags;
    UINT32 PenMask;
    UINT32 PenPressure;
    UINT32 PenRotation;
    INT32 PenTiltX;
    INT32 PenTiltY;
    UINT32 TouchFlags;
    UINT32 TouchMask;
    RECT TouchContact;
    RECT TouchContactRaw;
    UINT32 TouchOrientation;
    UINT32 TouchPressure;
};

static inline struct pointer_info *impl_from_ICoreWebView2PointerInfo( ICoreWebView2PointerInfo *iface )
{
    return CONTAINING_RECORD( iface, struct pointer_info, ICoreWebView2PointerInfo_iface );
}

IMPLEMENT_UNKNOWN( pointer_info, ICoreWebView2PointerInfo, {}, &IID_ICoreWebView2PointerInfo )

static HRESULT STDMETHODCALLTYPE pointer_info_get_PointerKind( ICoreWebView2PointerInfo *iface, DWORD *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PointerKind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PointerKind( ICoreWebView2PointerInfo *iface, DWORD value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PointerKind = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PointerId( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PointerId;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PointerId( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PointerId = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_FrameId( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->FrameId;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_FrameId( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->FrameId = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PointerFlags( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PointerFlags;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PointerFlags( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PointerFlags = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PointerDeviceRect( ICoreWebView2PointerInfo *iface, RECT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PointerDeviceRect;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PointerDeviceRect( ICoreWebView2PointerInfo *iface, RECT value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PointerDeviceRect = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_DisplayRect( ICoreWebView2PointerInfo *iface, RECT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->DisplayRect;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_DisplayRect( ICoreWebView2PointerInfo *iface, RECT value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->DisplayRect = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PixelLocation( ICoreWebView2PointerInfo *iface, POINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PixelLocation;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PixelLocation( ICoreWebView2PointerInfo *iface, POINT value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PixelLocation = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_HimetricLocation( ICoreWebView2PointerInfo *iface, POINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->HimetricLocation;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_HimetricLocation( ICoreWebView2PointerInfo *iface, POINT value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->HimetricLocation = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PixelLocationRaw( ICoreWebView2PointerInfo *iface, POINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PixelLocationRaw;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PixelLocationRaw( ICoreWebView2PointerInfo *iface, POINT value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PixelLocationRaw = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_HimetricLocationRaw( ICoreWebView2PointerInfo *iface, POINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->HimetricLocationRaw;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_HimetricLocationRaw( ICoreWebView2PointerInfo *iface, POINT value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->HimetricLocationRaw = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_Time( ICoreWebView2PointerInfo *iface, DWORD *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->Time;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_Time( ICoreWebView2PointerInfo *iface, DWORD value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->Time = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_HistoryCount( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->HistoryCount;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_HistoryCount( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->HistoryCount = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_InputData( ICoreWebView2PointerInfo *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->InputData;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_InputData( ICoreWebView2PointerInfo *iface, INT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->InputData = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_KeyStates( ICoreWebView2PointerInfo *iface, DWORD *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->KeyStates;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_KeyStates( ICoreWebView2PointerInfo *iface, DWORD value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->KeyStates = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PerformanceCount( ICoreWebView2PointerInfo *iface, UINT64 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PerformanceCount;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PerformanceCount( ICoreWebView2PointerInfo *iface, UINT64 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PerformanceCount = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_ButtonChangeKind( ICoreWebView2PointerInfo *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->ButtonChangeKind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_ButtonChangeKind( ICoreWebView2PointerInfo *iface, INT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->ButtonChangeKind = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PenFlags( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PenFlags;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PenFlags( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PenFlags = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PenMask( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PenMask;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PenMask( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PenMask = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PenPressure( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PenPressure;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PenPressure( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PenPressure = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PenRotation( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PenRotation;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PenRotation( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PenRotation = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PenTiltX( ICoreWebView2PointerInfo *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PenTiltX;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PenTiltX( ICoreWebView2PointerInfo *iface, INT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PenTiltX = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_PenTiltY( ICoreWebView2PointerInfo *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->PenTiltY;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_PenTiltY( ICoreWebView2PointerInfo *iface, INT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->PenTiltY = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_TouchFlags( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->TouchFlags;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_TouchFlags( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->TouchFlags = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_TouchMask( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->TouchMask;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_TouchMask( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->TouchMask = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_TouchContact( ICoreWebView2PointerInfo *iface, RECT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->TouchContact;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_TouchContact( ICoreWebView2PointerInfo *iface, RECT value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->TouchContact = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_TouchContactRaw( ICoreWebView2PointerInfo *iface, RECT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->TouchContactRaw;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_TouchContactRaw( ICoreWebView2PointerInfo *iface, RECT value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->TouchContactRaw = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_TouchOrientation( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->TouchOrientation;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_TouchOrientation( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->TouchOrientation = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_get_TouchPressure( ICoreWebView2PointerInfo *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PointerInfo( iface )->TouchPressure;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE pointer_info_put_TouchPressure( ICoreWebView2PointerInfo *iface, UINT32 value )
{
    impl_from_ICoreWebView2PointerInfo( iface )->TouchPressure = value;
    return S_OK;
}

#include "extra_pointer_info_vtbl.h"

HRESULT pointer_info_create( ICoreWebView2PointerInfo **out )
{
    struct pointer_info *p;
    if (!out) return E_POINTER;
    if (!(p = calloc( 1, sizeof(*p) ))) return E_OUTOFMEMORY;
    p->ICoreWebView2PointerInfo_iface.lpVtbl = &pointer_info_vtbl;
    p->ref = 1;
    *out = &p->ICoreWebView2PointerInfo_iface;
    return S_OK;
}

/* PrintSettings */

struct print_settings
{
    ICoreWebView2PrintSettings2 ICoreWebView2PrintSettings2_iface;
    LONG ref;
    COREWEBVIEW2_PRINT_ORIENTATION orientation;
    double scalefactor;
    double pagewidth;
    double pageheight;
    double margintop;
    double marginbottom;
    double marginleft;
    double marginright;
    BOOL shouldprintbackgrounds;
    BOOL shouldprintselectiononly;
    BOOL shouldprintheaderandfooter;
    WCHAR *header_title;
    WCHAR *footer_uri;
    WCHAR *page_ranges;
    INT32 pages_per_side;
    INT32 copies;
    COREWEBVIEW2_PRINT_COLLATION collation;
    COREWEBVIEW2_PRINT_COLOR_MODE color_mode;
    COREWEBVIEW2_PRINT_DUPLEX duplex;
    COREWEBVIEW2_PRINT_MEDIA_SIZE media_size;
    WCHAR *printer_name;
};

static inline struct print_settings *impl_from_ICoreWebView2PrintSettings2( ICoreWebView2PrintSettings2 *iface )
{
    return CONTAINING_RECORD( iface, struct print_settings, ICoreWebView2PrintSettings2_iface );
}

IMPLEMENT_UNKNOWN( print_settings, ICoreWebView2PrintSettings2, {
    free( object->header_title );
    free( object->footer_uri );
    free( object->page_ranges );
    free( object->printer_name );
}, &IID_ICoreWebView2PrintSettings, &IID_ICoreWebView2PrintSettings2 )

static HRESULT STDMETHODCALLTYPE print_settings_get_Orientation( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_ORIENTATION *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->orientation;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_Orientation( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_ORIENTATION value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->orientation = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_ScaleFactor( ICoreWebView2PrintSettings2 *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->scalefactor;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_ScaleFactor( ICoreWebView2PrintSettings2 *iface, double value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->scalefactor = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_PageWidth( ICoreWebView2PrintSettings2 *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->pagewidth;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_PageWidth( ICoreWebView2PrintSettings2 *iface, double value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->pagewidth = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_PageHeight( ICoreWebView2PrintSettings2 *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->pageheight;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_PageHeight( ICoreWebView2PrintSettings2 *iface, double value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->pageheight = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_MarginTop( ICoreWebView2PrintSettings2 *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->margintop;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_MarginTop( ICoreWebView2PrintSettings2 *iface, double value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->margintop = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_MarginBottom( ICoreWebView2PrintSettings2 *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->marginbottom;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_MarginBottom( ICoreWebView2PrintSettings2 *iface, double value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->marginbottom = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_MarginLeft( ICoreWebView2PrintSettings2 *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->marginleft;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_MarginLeft( ICoreWebView2PrintSettings2 *iface, double value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->marginleft = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_MarginRight( ICoreWebView2PrintSettings2 *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->marginright;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_MarginRight( ICoreWebView2PrintSettings2 *iface, double value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->marginright = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_ShouldPrintBackgrounds( ICoreWebView2PrintSettings2 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->shouldprintbackgrounds;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_ShouldPrintBackgrounds( ICoreWebView2PrintSettings2 *iface, BOOL value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->shouldprintbackgrounds = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_ShouldPrintSelectionOnly( ICoreWebView2PrintSettings2 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->shouldprintselectiononly;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_ShouldPrintSelectionOnly( ICoreWebView2PrintSettings2 *iface, BOOL value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->shouldprintselectiononly = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_ShouldPrintHeaderAndFooter( ICoreWebView2PrintSettings2 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->shouldprintheaderandfooter;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_ShouldPrintHeaderAndFooter( ICoreWebView2PrintSettings2 *iface, BOOL value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->shouldprintheaderandfooter = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_HeaderTitle( ICoreWebView2PrintSettings2 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2PrintSettings2( iface )->header_title ? impl_from_ICoreWebView2PrintSettings2( iface )->header_title : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_HeaderTitle( ICoreWebView2PrintSettings2 *iface, LPCWSTR value )
{
    struct print_settings *s = impl_from_ICoreWebView2PrintSettings2( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( s->header_title ); s->header_title = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_FooterUri( ICoreWebView2PrintSettings2 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2PrintSettings2( iface )->footer_uri ? impl_from_ICoreWebView2PrintSettings2( iface )->footer_uri : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_FooterUri( ICoreWebView2PrintSettings2 *iface, LPCWSTR value )
{
    struct print_settings *s = impl_from_ICoreWebView2PrintSettings2( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( s->footer_uri ); s->footer_uri = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_PageRanges( ICoreWebView2PrintSettings2 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2PrintSettings2( iface )->page_ranges ? impl_from_ICoreWebView2PrintSettings2( iface )->page_ranges : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_PageRanges( ICoreWebView2PrintSettings2 *iface, LPCWSTR value )
{
    struct print_settings *s = impl_from_ICoreWebView2PrintSettings2( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( s->page_ranges ); s->page_ranges = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_PrinterName( ICoreWebView2PrintSettings2 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2PrintSettings2( iface )->printer_name ? impl_from_ICoreWebView2PrintSettings2( iface )->printer_name : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_PrinterName( ICoreWebView2PrintSettings2 *iface, LPCWSTR value )
{
    struct print_settings *s = impl_from_ICoreWebView2PrintSettings2( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( s->printer_name ); s->printer_name = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_PagesPerSide( ICoreWebView2PrintSettings2 *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->pages_per_side;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_PagesPerSide( ICoreWebView2PrintSettings2 *iface, INT32 value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->pages_per_side = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_Copies( ICoreWebView2PrintSettings2 *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->copies;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_Copies( ICoreWebView2PrintSettings2 *iface, INT32 value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->copies = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_Collation( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_COLLATION *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->collation;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_Collation( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_COLLATION value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->collation = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_ColorMode( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_COLOR_MODE *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->color_mode;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_ColorMode( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_COLOR_MODE value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->color_mode = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_Duplex( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_DUPLEX *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->duplex;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_Duplex( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_DUPLEX value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->duplex = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_get_MediaSize( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_MEDIA_SIZE *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PrintSettings2( iface )->media_size;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE print_settings_put_MediaSize( ICoreWebView2PrintSettings2 *iface, COREWEBVIEW2_PRINT_MEDIA_SIZE value )
{
    impl_from_ICoreWebView2PrintSettings2( iface )->media_size = value;
    return S_OK;
}

#include "extra_print_settings_vtbl.h"

HRESULT print_settings_create( ICoreWebView2PrintSettings **out )
{
    struct print_settings *s;
    if (!out) return E_POINTER;
    if (!(s = calloc( 1, sizeof(*s) ))) return E_OUTOFMEMORY;
    s->ICoreWebView2PrintSettings2_iface.lpVtbl = &print_settings_vtbl;
    s->ref = 1;
    s->orientation = COREWEBVIEW2_PRINT_ORIENTATION_PORTRAIT;
    s->scalefactor = 1.0;
    s->pagewidth = 8.5;
    s->pageheight = 11.0;
    s->pages_per_side = 1;
    s->copies = 1;
    s->collation = COREWEBVIEW2_PRINT_COLLATION_DEFAULT;
    s->color_mode = COREWEBVIEW2_PRINT_COLOR_MODE_DEFAULT;
    s->duplex = COREWEBVIEW2_PRINT_DUPLEX_DEFAULT;
    s->media_size = COREWEBVIEW2_PRINT_MEDIA_SIZE_DEFAULT;
    s->header_title = wcsdup( L"" );
    s->footer_uri = wcsdup( L"" );
    s->page_ranges = wcsdup( L"" );
    s->printer_name = wcsdup( L"" );
    if (!s->header_title || !s->footer_uri || !s->page_ranges || !s->printer_name) { ICoreWebView2PrintSettings2_Release( &s->ICoreWebView2PrintSettings2_iface ); return E_OUTOFMEMORY; }
    *out = (ICoreWebView2PrintSettings *)&s->ICoreWebView2PrintSettings2_iface;
    return S_OK;
}
