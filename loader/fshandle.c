/*
 * Web file system handles (ICoreWebView2FileSystemHandle) and object collections
 * (ICoreWebView2ObjectCollection), posted to web content with
 * PostWebMessageAsJsonWithAdditionalObjects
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

/* ICoreWebView2FileSystemHandle */

struct fs_handle
{
    ICoreWebView2FileSystemHandle ICoreWebView2FileSystemHandle_iface;
    LONG ref;
    COREWEBVIEW2_FILE_SYSTEM_HANDLE_KIND kind;
    COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION permission;
    WCHAR *path;
};

static const ICoreWebView2FileSystemHandleVtbl fs_handle_vtbl;

static inline struct fs_handle *impl_from_ICoreWebView2FileSystemHandle( ICoreWebView2FileSystemHandle *iface )
{
    return CONTAINING_RECORD( iface, struct fs_handle, ICoreWebView2FileSystemHandle_iface );
}

IMPLEMENT_UNKNOWN( fs_handle, ICoreWebView2FileSystemHandle,
{
    free( object->path );
}, &IID_ICoreWebView2FileSystemHandle )

static HRESULT STDMETHODCALLTYPE fs_handle_get_Kind( ICoreWebView2FileSystemHandle *iface,
        COREWEBVIEW2_FILE_SYSTEM_HANDLE_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2FileSystemHandle( iface )->kind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE fs_handle_get_Path( ICoreWebView2FileSystemHandle *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2FileSystemHandle( iface )->path );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE fs_handle_get_Permission( ICoreWebView2FileSystemHandle *iface,
        COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2FileSystemHandle( iface )->permission;
    return S_OK;
}

#include "fs_handle_vtbl.h"

/* a fully qualified path: a drive letter and root (C:\...), or a UNC path (\\server\share) */
static BOOL fs_path_valid( const WCHAR *path )
{
    if (!path || !path[0]) return FALSE;
    if (((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
        path[1] == ':' && (path[2] == '\\' || path[2] == '/'))
        return TRUE;
    return (path[0] == '\\' && path[1] == '\\' && path[2] && path[2] != '\\');
}

HRESULT fs_handle_create( const WCHAR *path, COREWEBVIEW2_FILE_SYSTEM_HANDLE_KIND kind,
                          COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION permission,
                          ICoreWebView2FileSystemHandle **out )
{
    struct fs_handle *h;

    if (!out) return E_POINTER;
    *out = NULL;
    if (!fs_path_valid( path )) return E_INVALIDARG;
    if (permission != COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION_READ_ONLY &&
        permission != COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION_READ_WRITE)
        return E_INVALIDARG;
    if (!(h = calloc( 1, sizeof(*h) ))) return E_OUTOFMEMORY;
    h->ICoreWebView2FileSystemHandle_iface.lpVtbl = &fs_handle_vtbl;
    h->ref = 1;
    h->kind = kind;
    h->permission = permission;
    if (!(h->path = wcsdup( path )))
    {
        free( h );
        return E_OUTOFMEMORY;
    }
    *out = &h->ICoreWebView2FileSystemHandle_iface;
    return S_OK;
}

/* our own handles only: their paths go to the browser */
static struct fs_handle *fs_handle_from_unknown( IUnknown *unk )
{
    ICoreWebView2FileSystemHandle *iface;
    struct fs_handle *h = NULL;

    if (!unk || FAILED(IUnknown_QueryInterface( unk, &IID_ICoreWebView2FileSystemHandle, (void **)&iface )))
        return NULL;
    if (iface->lpVtbl == &fs_handle_vtbl) h = impl_from_ICoreWebView2FileSystemHandle( iface );
    ICoreWebView2FileSystemHandle_Release( iface );
    return h;
}

/* Appends the descriptions of a collection's objects to a message: count, then for each
 * one kind (-1 null, 0 file, 1 directory), read-write (0/1), Unix path, name. */
HRESULT fs_handles_write( struct msg_writer *w, ICoreWebView2ObjectCollectionView *objects )
{
    UINT32 count = 0, i;
    HRESULT hr;

    if (objects && FAILED(hr = ICoreWebView2ObjectCollectionView_get_Count( objects, &count ))) return hr;
    msg_add_int( w, count );
    for (i = 0; i < count; i++)
    {
        IUnknown *item = NULL;
        struct fs_handle *h;
        const WCHAR *name;
        char *unix_path;

        if (FAILED(hr = ICoreWebView2ObjectCollectionView_GetValueAtIndex( objects, i, &item ))) return hr;
        if (!item)
        {
            msg_add_int( w, -1 );
            msg_add_int( w, 0 );
            msg_add_str( w, "" );
            msg_add_str( w, "" );
            continue;
        }
        h = fs_handle_from_unknown( item );
        IUnknown_Release( item );
        if (!h)
        {
            WARN( "object %u is not a file system handle\n", i );
            return E_INVALIDARG;
        }
        if (!(unix_path = wine_get_unix_file_name( h->path )))
        {
            WARN( "no Unix path for %s\n", debugstr_w( h->path ) );
            return E_INVALIDARG;
        }
        /* the last component, as the DOM handle's name */
        name = h->path + wcslen( h->path );
        while (name > h->path && (name[-1] == '\\' || name[-1] == '/')) name--;
        {
            const WCHAR *end = name;
            WCHAR *copy;
            while (name > h->path && name[-1] != '\\' && name[-1] != '/' && name[-1] != ':') name--;
            copy = calloc( end - name + 1, sizeof(WCHAR) );
            if (copy) memcpy( copy, name, (end - name) * sizeof(WCHAR) );
            msg_add_int( w, h->kind == COREWEBVIEW2_FILE_SYSTEM_HANDLE_KIND_DIRECTORY ? 1 : 0 );
            msg_add_int( w, h->permission == COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION_READ_WRITE );
            msg_add_str( w, unix_path );
            msg_add_wstr( w, copy ? copy : L"" );
            free( copy );
        }
        HeapFree( GetProcessHeap(), 0, unix_path );
    }
    return S_OK;
}

/* ICoreWebView2ObjectCollection */

struct object_collection
{
    ICoreWebView2ObjectCollection ICoreWebView2ObjectCollection_iface;
    LONG ref;
    IUnknown **items;
    UINT count, capacity;
};

static inline struct object_collection *impl_from_ICoreWebView2ObjectCollection( ICoreWebView2ObjectCollection *iface )
{
    return CONTAINING_RECORD( iface, struct object_collection, ICoreWebView2ObjectCollection_iface );
}

IMPLEMENT_UNKNOWN( object_collection, ICoreWebView2ObjectCollection,
{
    UINT i;
    for (i = 0; i < object->count; i++) if (object->items[i]) IUnknown_Release( object->items[i] );
    free( object->items );
}, &IID_ICoreWebView2ObjectCollectionView, &IID_ICoreWebView2ObjectCollection )

static HRESULT STDMETHODCALLTYPE object_collection_get_Count( ICoreWebView2ObjectCollection *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ObjectCollection( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE object_collection_GetValueAtIndex( ICoreWebView2ObjectCollection *iface,
        UINT32 index, IUnknown **value )
{
    struct object_collection *c = impl_from_ICoreWebView2ObjectCollection( iface );

    if (!value) return E_POINTER;
    *value = NULL;
    if (index >= c->count) return E_BOUNDS;
    *value = c->items[index];
    if (*value) IUnknown_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE object_collection_RemoveValueAtIndex( ICoreWebView2ObjectCollection *iface,
        UINT32 index )
{
    struct object_collection *c = impl_from_ICoreWebView2ObjectCollection( iface );

    if (index >= c->count) return E_BOUNDS;
    if (c->items[index]) IUnknown_Release( c->items[index] );
    memmove( c->items + index, c->items + index + 1, (c->count - index - 1) * sizeof(*c->items) );
    c->count--;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE object_collection_InsertValueAtIndex( ICoreWebView2ObjectCollection *iface,
        UINT32 index, IUnknown *value )
{
    struct object_collection *c = impl_from_ICoreWebView2ObjectCollection( iface );

    if (index > c->count) return E_BOUNDS;
    if (c->count == c->capacity)
    {
        UINT capacity = c->capacity ? c->capacity * 2 : 4;
        IUnknown **items = realloc( c->items, capacity * sizeof(*items) );
        if (!items) return E_OUTOFMEMORY;
        c->items = items;
        c->capacity = capacity;
    }
    memmove( c->items + index + 1, c->items + index, (c->count - index) * sizeof(*c->items) );
    c->items[index] = value;
    if (value) IUnknown_AddRef( value );
    c->count++;
    return S_OK;
}

#include "object_collection_vtbl.h"

HRESULT object_collection_create( UINT32 count, IUnknown **items, ICoreWebView2ObjectCollection **out )
{
    struct object_collection *c;
    UINT32 i;

    if (!out) return E_POINTER;
    *out = NULL;
    if (count && !items) return E_INVALIDARG;
    if (!(c = calloc( 1, sizeof(*c) ))) return E_OUTOFMEMORY;
    c->ICoreWebView2ObjectCollection_iface.lpVtbl = &object_collection_vtbl;
    c->ref = 1;
    for (i = 0; i < count; i++)
    {
        HRESULT hr = object_collection_InsertValueAtIndex( &c->ICoreWebView2ObjectCollection_iface, i, items[i] );
        if (FAILED(hr))
        {
            ICoreWebView2ObjectCollection_Release( &c->ICoreWebView2ObjectCollection_iface );
            return hr;
        }
    }
    *out = &c->ICoreWebView2ObjectCollection_iface;
    return S_OK;
}
