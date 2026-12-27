/*
 * More WebView2 helper objects: shared buffers, process failure arguments,
 * collection views
 *
 * Copyright 2026 Jabern
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <ctype.h>
#include "private.h"
#include "shlobj.h"
#include "args.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

/* ObjectCollectionView */

struct object_view
{
    ICoreWebView2ObjectCollectionView ICoreWebView2ObjectCollectionView_iface;
    LONG ref;
    IUnknown **items;
    UINT count;
};

static inline struct object_view *impl_from_ICoreWebView2ObjectCollectionView(
        ICoreWebView2ObjectCollectionView *iface )
{
    return CONTAINING_RECORD( iface, struct object_view, ICoreWebView2ObjectCollectionView_iface );
}

IMPLEMENT_UNKNOWN( object_view, ICoreWebView2ObjectCollectionView,
{
    UINT i;
    for (i = 0; i < object->count; i++) if (object->items[i]) IUnknown_Release( object->items[i] );
    free( object->items );
}, &IID_ICoreWebView2ObjectCollectionView )

static HRESULT STDMETHODCALLTYPE object_view_get_Count( ICoreWebView2ObjectCollectionView *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ObjectCollectionView( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE object_view_GetValueAtIndex( ICoreWebView2ObjectCollectionView *iface,
        UINT32 index, IUnknown **value )
{
    struct object_view *v = impl_from_ICoreWebView2ObjectCollectionView( iface );
    if (!value) return E_POINTER;
    *value = NULL;
    if (index >= v->count) return E_BOUNDS;
    *value = v->items[index];
    if (*value) IUnknown_AddRef( *value );
    return S_OK;
}

#include "extra_object_view_vtbl.h"

HRESULT object_collection_view_create( IUnknown **items, UINT count, ICoreWebView2ObjectCollectionView **out )
{
    struct object_view *v;
    UINT i;

    if (!out) return E_POINTER;
    if (!(v = calloc( 1, sizeof(*v) ))) return E_OUTOFMEMORY;
    v->ICoreWebView2ObjectCollectionView_iface.lpVtbl = &object_view_vtbl;
    v->ref = 1;
    if (count && !(v->items = calloc( count, sizeof(*v->items) )))
    {
        free( v );
        return E_OUTOFMEMORY;
    }
    for (i = 0; i < count; i++)
    {
        v->items[i] = items[i];
        if (v->items[i]) IUnknown_AddRef( v->items[i] );
    }
    v->count = count;
    *out = &v->ICoreWebView2ObjectCollectionView_iface;
    return S_OK;
}

HRESULT object_collection_view_create_empty( ICoreWebView2ObjectCollectionView **out )
{
    return object_collection_view_create( NULL, 0, out );
}

/* RegionRectCollectionView */

struct region_rects
{
    ICoreWebView2RegionRectCollectionView ICoreWebView2RegionRectCollectionView_iface;
    LONG ref;
    RECT *rects;
    UINT count;
};

static inline struct region_rects *impl_from_ICoreWebView2RegionRectCollectionView(
        ICoreWebView2RegionRectCollectionView *iface )
{
    return CONTAINING_RECORD( iface, struct region_rects, ICoreWebView2RegionRectCollectionView_iface );
}

IMPLEMENT_UNKNOWN( region_rects, ICoreWebView2RegionRectCollectionView,
{
    free( object->rects );
}, &IID_ICoreWebView2RegionRectCollectionView )

static HRESULT STDMETHODCALLTYPE region_rects_get_Count( ICoreWebView2RegionRectCollectionView *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2RegionRectCollectionView( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE region_rects_GetValueAtIndex( ICoreWebView2RegionRectCollectionView *iface,
        UINT32 index, RECT *value )
{
    struct region_rects *r = impl_from_ICoreWebView2RegionRectCollectionView( iface );
    if (!value) return E_POINTER;
    if (index >= r->count) return E_BOUNDS;
    *value = r->rects[index];
    return S_OK;
}

#include "extra_region_rects_vtbl.h"

HRESULT region_rects_create( const RECT *rects, UINT count, ICoreWebView2RegionRectCollectionView **out )
{
    struct region_rects *r;

    if (!out) return E_POINTER;
    if (!(r = calloc( 1, sizeof(*r) ))) return E_OUTOFMEMORY;
    r->ICoreWebView2RegionRectCollectionView_iface.lpVtbl = &region_rects_vtbl;
    r->ref = 1;
    if (count)
    {
        if (!(r->rects = calloc( count, sizeof(*r->rects) )))
        {
            free( r );
            return E_OUTOFMEMORY;
        }
        memcpy( r->rects, rects, count * sizeof(*r->rects) );
        r->count = count;
    }
    *out = &r->ICoreWebView2RegionRectCollectionView_iface;
    return S_OK;
}

HRESULT region_rects_create_empty( ICoreWebView2RegionRectCollectionView **out )
{
    return region_rects_create( NULL, 0, out );
}

/* ProcessFailedEventArgs */

struct process_failed
{
    ICoreWebView2ProcessFailedEventArgs4 ICoreWebView2ProcessFailedEventArgs4_iface;
    LONG ref;
    COREWEBVIEW2_PROCESS_FAILED_KIND kind;
    COREWEBVIEW2_PROCESS_FAILED_REASON reason;
    int exit_code;
    WCHAR *description;
    ICoreWebView2FrameInfoCollection *frames;   /* for a frame's process only */
};

static inline struct process_failed *impl_from_ICoreWebView2ProcessFailedEventArgs4(
        ICoreWebView2ProcessFailedEventArgs4 *iface )
{
    return CONTAINING_RECORD( iface, struct process_failed, ICoreWebView2ProcessFailedEventArgs4_iface );
}

IMPLEMENT_UNKNOWN( process_failed, ICoreWebView2ProcessFailedEventArgs4,
{
    free( object->description );
    if (object->frames) ICoreWebView2FrameInfoCollection_Release( object->frames );
}, &IID_ICoreWebView2ProcessFailedEventArgs, &IID_ICoreWebView2ProcessFailedEventArgs2,
   &IID_ICoreWebView2ProcessFailedEventArgs3,
   &IID_ICoreWebView2ProcessFailedEventArgs4 )

static HRESULT STDMETHODCALLTYPE process_failed_get_ProcessFailedKind( ICoreWebView2ProcessFailedEventArgs4 *iface,
        COREWEBVIEW2_PROCESS_FAILED_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ProcessFailedEventArgs4( iface )->kind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE process_failed_get_Reason( ICoreWebView2ProcessFailedEventArgs4 *iface,
        COREWEBVIEW2_PROCESS_FAILED_REASON *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ProcessFailedEventArgs4( iface )->reason;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE process_failed_get_ExitCode( ICoreWebView2ProcessFailedEventArgs4 *iface,
        int *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ProcessFailedEventArgs4( iface )->exit_code;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE process_failed_get_ProcessDescription( ICoreWebView2ProcessFailedEventArgs4 *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ProcessFailedEventArgs4( iface )->description );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE process_failed_get_FrameInfosForFailedProcess(
        ICoreWebView2ProcessFailedEventArgs4 *iface, ICoreWebView2FrameInfoCollection **frames )
{
    if (!frames) return E_POINTER;
    if ((*frames = impl_from_ICoreWebView2ProcessFailedEventArgs4( iface )->frames))
        ICoreWebView2FrameInfoCollection_AddRef( *frames );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE process_failed_get_FailureSourceModulePath(
        ICoreWebView2ProcessFailedEventArgs4 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    (void)iface;
    *value = wcsdup_co( L"" );   /* for modules Windows' code integrity refused */
    return *value ? S_OK : E_OUTOFMEMORY;
}

/* The browser writes no crash dumps (breakpad and crashpad are off), and the API returns
 * null when a failure produced no report */
static HRESULT STDMETHODCALLTYPE process_failed_get_CrashReport( ICoreWebView2ProcessFailedEventArgs4 *iface,
        ICoreWebView2CrashReport **value )
{
    if (!value) return E_POINTER;
    *value = NULL;
    return S_OK;
}

#include "extra_process_failed_vtbl.h"

HRESULT process_failed_args_create( COREWEBVIEW2_PROCESS_FAILED_KIND kind,
        COREWEBVIEW2_PROCESS_FAILED_REASON reason, int exit_code,
        const WCHAR *description, ICoreWebView2FrameInfoCollection *frames,
        ICoreWebView2ProcessFailedEventArgs **out )
{
    struct process_failed *args;

    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->ICoreWebView2ProcessFailedEventArgs4_iface.lpVtbl = &process_failed_vtbl;
    args->ref = 1;
    args->kind = kind;
    args->reason = reason;
    args->exit_code = exit_code;
    args->description = wcsdup( description ? description : L"" );
    if (!args->description)
    {
        free( args );
        return E_OUTOFMEMORY;
    }
    if ((args->frames = frames)) ICoreWebView2FrameInfoCollection_AddRef( frames );
    *out = (ICoreWebView2ProcessFailedEventArgs *)&args->ICoreWebView2ProcessFailedEventArgs4_iface;
    return S_OK;
}

/* SharedBuffer */

struct shared_stream
{
    IStream IStream_iface;
    LONG ref;
    struct shared_buffer *owner;
    UINT64 pos;
};

struct shared_buffer
{
    ICoreWebView2SharedBuffer ICoreWebView2SharedBuffer_iface;
    LONG ref;
    UINT64 size;
    HANDLE mapping;
    BYTE *buffer;
    WCHAR *path;
    BOOL closed;
};

static inline struct shared_buffer *impl_from_ICoreWebView2SharedBuffer( ICoreWebView2SharedBuffer *iface )
{
    return CONTAINING_RECORD( iface, struct shared_buffer, ICoreWebView2SharedBuffer_iface );
}

static inline struct shared_stream *impl_from_IStream( IStream *iface )
{
    return CONTAINING_RECORD( iface, struct shared_stream, IStream_iface );
}

static void shared_buffer_unmap( struct shared_buffer *buffer, BOOL delete_file )
{
    if (buffer->buffer)
    {
        UnmapViewOfFile( buffer->buffer );
        buffer->buffer = NULL;
    }
    if (buffer->mapping)
    {
        CloseHandle( buffer->mapping );
        buffer->mapping = NULL;
    }
    if (delete_file && buffer->path) DeleteFileW( buffer->path );
}

IMPLEMENT_UNKNOWN( shared_buffer, ICoreWebView2SharedBuffer,
{
    shared_buffer_unmap( object, TRUE );
    free( object->path );
}, &IID_ICoreWebView2SharedBuffer )

static HRESULT STDMETHODCALLTYPE shared_buffer_get_Size( ICoreWebView2SharedBuffer *iface, UINT64 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2SharedBuffer( iface )->size;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_buffer_get_Buffer( ICoreWebView2SharedBuffer *iface, BYTE **value )
{
    struct shared_buffer *buffer = impl_from_ICoreWebView2SharedBuffer( iface );
    if (!value) return E_POINTER;
    *value = buffer->closed ? NULL : buffer->buffer;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_buffer_get_FileMappingHandle( ICoreWebView2SharedBuffer *iface, HANDLE *value )
{
    struct shared_buffer *buffer = impl_from_ICoreWebView2SharedBuffer( iface );
    if (!value) return E_POINTER;
    *value = buffer->closed ? NULL : buffer->mapping;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_buffer_Close( ICoreWebView2SharedBuffer *iface )
{
    struct shared_buffer *buffer = impl_from_ICoreWebView2SharedBuffer( iface );
    if (buffer->closed) return S_OK;
    buffer->closed = TRUE;
    shared_buffer_unmap( buffer, TRUE );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_stream_QueryInterface( IStream *iface, REFIID iid, void **out )
{
    if (!out) return E_POINTER;
    if (IsEqualIID( iid, &IID_IUnknown ) || IsEqualIID( iid, &IID_IStream ) || IsEqualIID( iid, &IID_ISequentialStream ))
    {
        *out = iface;
        IUnknown_AddRef( (IUnknown *)iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE shared_stream_AddRef( IStream *iface )
{
    return InterlockedIncrement( &impl_from_IStream( iface )->ref );
}

static ULONG STDMETHODCALLTYPE shared_stream_Release( IStream *iface )
{
    struct shared_stream *stream = impl_from_IStream( iface );
    ULONG ref = InterlockedDecrement( &stream->ref );
    if (!ref)
    {
        ICoreWebView2SharedBuffer_Release( &stream->owner->ICoreWebView2SharedBuffer_iface );
        free( stream );
    }
    return ref;
}

static HRESULT STDMETHODCALLTYPE shared_stream_Read( IStream *iface, void *data, ULONG count, ULONG *read )
{
    struct shared_stream *stream = impl_from_IStream( iface );
    struct shared_buffer *owner = stream->owner;
    ULONG available;

    if (!data && count) return E_POINTER;
    if (read) *read = 0;
    if (owner->closed || !owner->buffer) return E_FAIL;
    if (stream->pos >= owner->size) return S_OK;
    available = (ULONG)min( count, owner->size - stream->pos );
    if (available) memcpy( data, owner->buffer + stream->pos, available );
    stream->pos += available;
    if (read) *read = available;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_stream_Write( IStream *iface, const void *data, ULONG count, ULONG *written )
{
    struct shared_stream *stream = impl_from_IStream( iface );
    struct shared_buffer *owner = stream->owner;
    ULONG available;

    if (!data && count) return E_POINTER;
    if (written) *written = 0;
    if (owner->closed || !owner->buffer) return E_FAIL;
    if (stream->pos >= owner->size) return E_OUTOFMEMORY;
    available = (ULONG)min( count, owner->size - stream->pos );
    if (available) memcpy( owner->buffer + stream->pos, data, available );
    stream->pos += available;
    if (written) *written = available;
    return available == count ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE shared_stream_Seek( IStream *iface, LARGE_INTEGER move, DWORD origin,
        ULARGE_INTEGER *new_pos )
{
    struct shared_stream *stream = impl_from_IStream( iface );
    LONGLONG pos;

    switch (origin)
    {
    case STREAM_SEEK_SET: pos = move.QuadPart; break;
    case STREAM_SEEK_CUR: pos = stream->pos + move.QuadPart; break;
    case STREAM_SEEK_END: pos = stream->owner->size + move.QuadPart; break;
    default: return STG_E_INVALIDFUNCTION;
    }
    if (pos < 0) return STG_E_INVALIDFUNCTION;
    stream->pos = pos;
    if (new_pos) new_pos->QuadPart = pos;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_stream_SetSize( IStream *iface, ULARGE_INTEGER size )
{
    return size.QuadPart == impl_from_IStream( iface )->owner->size ? S_OK : E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE shared_stream_CopyTo( IStream *iface, IStream *dest, ULARGE_INTEGER count,
        ULARGE_INTEGER *read, ULARGE_INTEGER *written )
{
    struct shared_stream *stream = impl_from_IStream( iface );
    struct shared_buffer *owner = stream->owner;
    ULARGE_INTEGER done, dummy;
    HRESULT hr;

    if (!read) read = &done;
    if (!written) written = &dummy;
    read->QuadPart = written->QuadPart = 0;
    if (!dest) return E_POINTER;
    if (owner->closed || !owner->buffer) return E_FAIL;
    {
        UINT64 available = owner->size - stream->pos;
        UINT64 todo = count.QuadPart && count.QuadPart < available ? count.QuadPart : available;
        hr = IStream_Write( dest, owner->buffer + stream->pos, (ULONG)todo, NULL );
        if (FAILED(hr)) return hr;
        stream->pos += todo;
        read->QuadPart = written->QuadPart = todo;
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_stream_Stat( IStream *iface, STATSTG *stat, DWORD flags )
{
    struct shared_stream *stream = impl_from_IStream( iface );
    if (!stat) return STG_E_INVALIDPOINTER;
    memset( stat, 0, sizeof(*stat) );
    if (!(flags & STATFLAG_NONAME))
    {
        if (!(stat->pwcsName = CoTaskMemAlloc( 15 * sizeof(WCHAR) ))) return E_OUTOFMEMORY;
        wcscpy( stat->pwcsName, L"WebView2Buffer" );
    }
    stat->type = STGTY_STREAM;
    stat->cbSize.QuadPart = stream->owner->size;
    stat->grfMode = STGM_READWRITE | STGM_SHARE_EXCLUSIVE;
    return S_OK;
}

static const IStreamVtbl shared_stream_vtbl;

static HRESULT STDMETHODCALLTYPE shared_stream_Clone( IStream *iface, IStream **out )
{
    struct shared_stream *stream = impl_from_IStream( iface );
    struct shared_stream *copy;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!(copy = calloc( 1, sizeof(*copy) ))) return E_OUTOFMEMORY;
    copy->IStream_iface.lpVtbl = &shared_stream_vtbl;
    copy->ref = 1;
    copy->owner = stream->owner;
    copy->pos = stream->pos;
    ICoreWebView2SharedBuffer_AddRef( &stream->owner->ICoreWebView2SharedBuffer_iface );
    *out = &copy->IStream_iface;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_stream_Commit( IStream *iface, DWORD flags )
{
    (void)iface; (void)flags;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_stream_Revert( IStream *iface )
{
    (void)iface;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_stream_LockRegion( IStream *iface, ULARGE_INTEGER offset,
        ULARGE_INTEGER count, DWORD type )
{
    (void)iface; (void)offset; (void)count; (void)type;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE shared_stream_UnlockRegion( IStream *iface, ULARGE_INTEGER offset,
        ULARGE_INTEGER count, DWORD type )
{
    (void)iface; (void)offset; (void)count; (void)type;
    return S_OK;
}

static const IStreamVtbl shared_stream_vtbl =
{
    shared_stream_QueryInterface,
    shared_stream_AddRef,
    shared_stream_Release,
    shared_stream_Read,
    shared_stream_Write,
    shared_stream_Seek,
    shared_stream_SetSize,
    shared_stream_CopyTo,
    shared_stream_Commit,
    shared_stream_Revert,
    shared_stream_LockRegion,
    shared_stream_UnlockRegion,
    shared_stream_Stat,
    shared_stream_Clone,
};

static HRESULT STDMETHODCALLTYPE shared_buffer_OpenStream( ICoreWebView2SharedBuffer *iface, IStream **value )
{
    struct shared_buffer *buffer = impl_from_ICoreWebView2SharedBuffer( iface );
    struct shared_stream *stream;

    if (!value) return E_POINTER;
    *value = NULL;
    if (buffer->closed || !buffer->buffer) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!(stream = calloc( 1, sizeof(*stream) ))) return E_OUTOFMEMORY;
    stream->IStream_iface.lpVtbl = &shared_stream_vtbl;
    stream->ref = 1;
    stream->owner = buffer;
    ICoreWebView2SharedBuffer_AddRef( &buffer->ICoreWebView2SharedBuffer_iface );
    *value = &stream->IStream_iface;
    return S_OK;
}

#include "extra_shared_buffer_vtbl.h"

HRESULT shared_buffer_create( UINT64 size, ICoreWebView2SharedBuffer **out )
{
    static LONG next_id;
    struct shared_buffer *buffer;
    ULONGLONG map_size;
    WCHAR temp[MAX_PATH], path[MAX_PATH];
    HANDLE file = INVALID_HANDLE_VALUE;
    DWORD last_error = ERROR_FILE_NOT_FOUND;
    int attempt;

    if (!out) return E_POINTER;
    *out = NULL;
    if (!size) return E_INVALIDARG;
    if (!(buffer = calloc( 1, sizeof(*buffer) ))) return E_OUTOFMEMORY;
    buffer->ICoreWebView2SharedBuffer_iface.lpVtbl = &shared_buffer_vtbl;
    buffer->ref = 1;
    buffer->size = size;
    map_size = max( size, (UINT64)4096 );
    if (GetTempPathW( ARRAY_SIZE(temp), temp ))
    {
        for (attempt = 0; attempt < 32; attempt++)
        {
            swprintf( path, ARRAY_SIZE(path), L"%lswv2-shared-%lu-%ld.bin", temp,
                      (unsigned long)GetCurrentProcessId(), (long)InterlockedIncrement( &next_id ) );
            file = CreateFileW( path, GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, NULL );
            if (file != INVALID_HANDLE_VALUE) break;
            last_error = GetLastError();
            if (last_error != ERROR_FILE_EXISTS && last_error != ERROR_ALREADY_EXISTS) break;
        }
    }
    if (file != INVALID_HANDLE_VALUE)
    {
        buffer->mapping = CreateFileMappingW( file, NULL, PAGE_READWRITE,
                                              (DWORD)(map_size >> 32), (DWORD)map_size, NULL );
        CloseHandle( file );
        if (buffer->mapping)
        {
            buffer->path = wcsdup( path );
            if (!buffer->path)
            {
                CloseHandle( buffer->mapping );
                DeleteFileW( path );
                free( buffer );
                return E_OUTOFMEMORY;
            }
        }
        else DeleteFileW( path );
    }
    if (!buffer->mapping)
        buffer->mapping = CreateFileMappingW( INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                              (DWORD)(map_size >> 32), (DWORD)map_size, NULL );
    if (!buffer->mapping)
    {
        free( buffer );
        return HRESULT_FROM_WIN32( GetLastError() );
    }
    if (!(buffer->buffer = MapViewOfFile( buffer->mapping, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)map_size )))
    {
        CloseHandle( buffer->mapping );
        if (buffer->path) DeleteFileW( buffer->path );
        free( buffer->path );
        free( buffer );
        return HRESULT_FROM_WIN32( GetLastError() );
    }
    *out = &buffer->ICoreWebView2SharedBuffer_iface;
    return S_OK;
}

const BYTE *shared_buffer_data( ICoreWebView2SharedBuffer *iface, UINT64 *size )
{
    struct shared_buffer *buffer = impl_from_ICoreWebView2SharedBuffer( iface );
    if (size) *size = buffer->size;
    return buffer->closed ? NULL : buffer->buffer;
}

HRESULT shared_buffer_post_to_script( struct host *host, UINT view, UINT32 frame_id,
        ICoreWebView2SharedBuffer *buffer, COREWEBVIEW2_SHARED_BUFFER_ACCESS access, LPCWSTR additional_data )
{
    const BYTE *data;
    const WCHAR *buffer_path;
    UINT64 size = 0;
    char *unix_path = NULL;
    struct msg_writer w;

    if (!buffer) return E_INVALIDARG;
    if (access != COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_ONLY &&
        access != COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_WRITE) return E_INVALIDARG;
    data = shared_buffer_data( buffer, &size );
    if (!data) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (size > 256 * 1024 * 1024) return E_OUTOFMEMORY;
    buffer_path = impl_from_ICoreWebView2SharedBuffer( buffer )->path;
    if (buffer_path) unix_path = wine_get_unix_file_name( buffer_path );
    msg_start( &w, WV2_POST_SHARED_BUFFER, view, 0 );
    msg_add_int( &w, frame_id );
    msg_add_int( &w, access );
    msg_add_wstr( &w, additional_data ? additional_data : L"" );
    msg_add_str( &w, unix_path ? unix_path : "" );
    msg_add_int( &w, size );
    msg_add( &w, data, (UINT)size );
    if (unix_path) HeapFree( GetProcessHeap(), 0, unix_path );
    return host_send( host, &w );
}

/* WindowFeatures */

struct window_features
{
    ICoreWebView2WindowFeatures ICoreWebView2WindowFeatures_iface;
    LONG ref;
    BOOL has_position, has_size, menu_bar, status_bar, toolbar, scrollbars;
    UINT32 left, top, height, width;
};

static inline struct window_features *impl_from_ICoreWebView2WindowFeatures( ICoreWebView2WindowFeatures *iface )
{
    return CONTAINING_RECORD( iface, struct window_features, ICoreWebView2WindowFeatures_iface );
}

IMPLEMENT_UNKNOWN( window_features, ICoreWebView2WindowFeatures, {}, &IID_ICoreWebView2WindowFeatures )

static HRESULT STDMETHODCALLTYPE window_features_get_HasPosition( ICoreWebView2WindowFeatures *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->has_position;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_features_get_HasSize( ICoreWebView2WindowFeatures *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->has_size;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_features_get_Left( ICoreWebView2WindowFeatures *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->left;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_features_get_Top( ICoreWebView2WindowFeatures *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->top;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_features_get_Height( ICoreWebView2WindowFeatures *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->height;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_features_get_Width( ICoreWebView2WindowFeatures *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->width;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_features_get_ShouldDisplayMenuBar( ICoreWebView2WindowFeatures *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->menu_bar;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_features_get_ShouldDisplayStatus( ICoreWebView2WindowFeatures *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->status_bar;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_features_get_ShouldDisplayToolbar( ICoreWebView2WindowFeatures *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->toolbar;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE window_features_get_ShouldDisplayScrollBars( ICoreWebView2WindowFeatures *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WindowFeatures( iface )->scrollbars;
    return S_OK;
}

#include "extra_window_features_vtbl.h"

HRESULT window_features_create_ex( BOOL has_position, UINT32 left, UINT32 top,
        BOOL has_size, UINT32 width, UINT32 height,
        BOOL menu_bar, BOOL status_bar, BOOL toolbar, BOOL scrollbars,
        ICoreWebView2WindowFeatures **out )
{
    struct window_features *w;
    if (!out) return E_POINTER;
    if (!(w = calloc( 1, sizeof(*w) ))) return E_OUTOFMEMORY;
    w->ICoreWebView2WindowFeatures_iface.lpVtbl = &window_features_vtbl;
    w->ref = 1;
    w->has_position = has_position;
    w->has_size = has_size;
    w->left = left;
    w->top = top;
    w->width = width;
    w->height = height;
    w->menu_bar = menu_bar;
    w->status_bar = status_bar;
    w->toolbar = toolbar;
    w->scrollbars = scrollbars;
    *out = &w->ICoreWebView2WindowFeatures_iface;
    return S_OK;
}

HRESULT window_features_create( ICoreWebView2WindowFeatures **out )
{
    return window_features_create_ex( FALSE, 0, 0, FALSE, 0, 0, TRUE, TRUE, TRUE, TRUE, out );
}

/* Cookie and CookieManager */

struct cookie
{
    ICoreWebView2Cookie ICoreWebView2Cookie_iface;
    LONG ref;
    WCHAR *name, *value, *domain, *path;
    double expires;
    BOOL http_only, secure, session;
    COREWEBVIEW2_COOKIE_SAME_SITE_KIND same_site;
};

static inline struct cookie *impl_from_ICoreWebView2Cookie( ICoreWebView2Cookie *iface )
{
    return CONTAINING_RECORD( iface, struct cookie, ICoreWebView2Cookie_iface );
}

IMPLEMENT_UNKNOWN( cookie, ICoreWebView2Cookie,
{
    free( object->name );
    free( object->value );
    free( object->domain );
    free( object->path );
}, &IID_ICoreWebView2Cookie )

static HRESULT STDMETHODCALLTYPE cookie_get_Name( ICoreWebView2Cookie *iface, LPWSTR *name )
{
    if (!name) return E_POINTER;
    *name = wcsdup_co( impl_from_ICoreWebView2Cookie( iface )->name );
    return *name ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE cookie_get_Value( ICoreWebView2Cookie *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2Cookie( iface )->value );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE cookie_put_Value( ICoreWebView2Cookie *iface, LPCWSTR value )
{
    struct cookie *c = impl_from_ICoreWebView2Cookie( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( c->value );
    c->value = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_get_Domain( ICoreWebView2Cookie *iface, LPWSTR *domain )
{
    if (!domain) return E_POINTER;
    *domain = wcsdup_co( impl_from_ICoreWebView2Cookie( iface )->domain );
    return *domain ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE cookie_get_Path( ICoreWebView2Cookie *iface, LPWSTR *path )
{
    if (!path) return E_POINTER;
    *path = wcsdup_co( impl_from_ICoreWebView2Cookie( iface )->path );
    return *path ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE cookie_get_Expires( ICoreWebView2Cookie *iface, double *expires )
{
    if (!expires) return E_POINTER;
    *expires = impl_from_ICoreWebView2Cookie( iface )->expires;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_put_Expires( ICoreWebView2Cookie *iface, double expires )
{
    struct cookie *c = impl_from_ICoreWebView2Cookie( iface );
    c->expires = expires;
    c->session = expires <= 0.0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_get_IsHttpOnly( ICoreWebView2Cookie *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Cookie( iface )->http_only;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_put_IsHttpOnly( ICoreWebView2Cookie *iface, BOOL value )
{
    impl_from_ICoreWebView2Cookie( iface )->http_only = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_get_SameSite( ICoreWebView2Cookie *iface,
        COREWEBVIEW2_COOKIE_SAME_SITE_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Cookie( iface )->same_site;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_put_SameSite( ICoreWebView2Cookie *iface,
        COREWEBVIEW2_COOKIE_SAME_SITE_KIND value )
{
    impl_from_ICoreWebView2Cookie( iface )->same_site = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_get_IsSecure( ICoreWebView2Cookie *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Cookie( iface )->secure;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_put_IsSecure( ICoreWebView2Cookie *iface, BOOL value )
{
    impl_from_ICoreWebView2Cookie( iface )->secure = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_get_IsSession( ICoreWebView2Cookie *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Cookie( iface )->session;
    return S_OK;
}

#include "extra_cookie_vtbl.h"

static ICoreWebView2Cookie *cookie_create( const WCHAR *name, const WCHAR *value, const WCHAR *domain,
        const WCHAR *path )
{
    struct cookie *c;
    if (!(c = calloc( 1, sizeof(*c) ))) return NULL;
    c->ICoreWebView2Cookie_iface.lpVtbl = &cookie_vtbl;
    c->ref = 1;
    c->name = wcsdup( name ? name : L"" );
    c->value = wcsdup( value ? value : L"" );
    c->domain = wcsdup( domain ? domain : L"" );
    c->path = wcsdup( path ? path : L"/" );
    c->session = TRUE;
    c->expires = -1.0;
    c->same_site = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX;
    if (!c->name || !c->value || !c->domain || !c->path)
    {
        ICoreWebView2Cookie_Release( &c->ICoreWebView2Cookie_iface );
        return NULL;
    }
    return &c->ICoreWebView2Cookie_iface;
}

struct cookie_list
{
    ICoreWebView2CookieList ICoreWebView2CookieList_iface;
    LONG ref;
    ICoreWebView2Cookie **items;
    UINT count;
};

static inline struct cookie_list *impl_from_ICoreWebView2CookieList( ICoreWebView2CookieList *iface )
{
    return CONTAINING_RECORD( iface, struct cookie_list, ICoreWebView2CookieList_iface );
}

IMPLEMENT_UNKNOWN( cookie_list, ICoreWebView2CookieList,
{
    UINT i;
    for (i = 0; i < object->count; i++) ICoreWebView2Cookie_Release( object->items[i] );
    free( object->items );
}, &IID_ICoreWebView2CookieList )

static HRESULT STDMETHODCALLTYPE cookie_list_get_Count( ICoreWebView2CookieList *iface, UINT *count )
{
    if (!count) return E_POINTER;
    *count = impl_from_ICoreWebView2CookieList( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_list_GetValueAtIndex( ICoreWebView2CookieList *iface, UINT index,
        ICoreWebView2Cookie **cookie )
{
    struct cookie_list *list = impl_from_ICoreWebView2CookieList( iface );
    if (!cookie) return E_POINTER;
    *cookie = NULL;
    if (index >= list->count) return E_BOUNDS;
    *cookie = list->items[index];
    ICoreWebView2Cookie_AddRef( *cookie );
    return S_OK;
}

#include "extra_cookie_list_vtbl.h"

static ICoreWebView2CookieList *cookie_list_create( ICoreWebView2Cookie **items, UINT count )
{
    struct cookie_list *list;
    if (!(list = calloc( 1, sizeof(*list) ))) return NULL;
    list->ICoreWebView2CookieList_iface.lpVtbl = &cookie_list_vtbl;
    list->ref = 1;
    if (count && !(list->items = calloc( count, sizeof(*list->items) )))
    {
        free( list );
        return NULL;
    }
    list->count = count;
    for (UINT i = 0; i < count; i++)
    {
        list->items[i] = items[i];
        ICoreWebView2Cookie_AddRef( list->items[i] );
    }
    return &list->ICoreWebView2CookieList_iface;
}

struct cookie_manager
{
    ICoreWebView2CookieManager ICoreWebView2CookieManager_iface;
    LONG ref;
    struct host *host;
    UINT view;
};

struct cookie_pending
{
    struct list entry;
    struct host *host;
    UINT req;
    IUnknown *handler;
};

static struct list cookie_pending = LIST_INIT( cookie_pending );

static inline struct cookie_manager *impl_from_ICoreWebView2CookieManager( ICoreWebView2CookieManager *iface )
{
    return CONTAINING_RECORD( iface, struct cookie_manager, ICoreWebView2CookieManager_iface );
}

IMPLEMENT_UNKNOWN( cookie_manager, ICoreWebView2CookieManager,
{
    if (object->host) host_release( object->host );
}, &IID_ICoreWebView2CookieManager )

static HRESULT STDMETHODCALLTYPE cookie_manager_CreateCookie( ICoreWebView2CookieManager *iface, LPCWSTR name,
        LPCWSTR value, LPCWSTR domain, LPCWSTR path, ICoreWebView2Cookie **cookie )
{
    ICoreWebView2Cookie *created;
    (void)iface;
    if (!cookie) return E_POINTER;
    *cookie = NULL;
    if (!name || !value || !domain || !path) return E_INVALIDARG;
    created = cookie_create( name, value, domain, path );
    if (!created) return E_OUTOFMEMORY;
    *cookie = created;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_manager_CopyCookie( ICoreWebView2CookieManager *iface,
        ICoreWebView2Cookie *cookie_param, ICoreWebView2Cookie **cookie )
{
    ICoreWebView2Cookie *copy;
    LPWSTR name = NULL, value = NULL, domain = NULL, path = NULL;
    double expires = -1.0;
    BOOL http_only = FALSE, secure = FALSE;
    COREWEBVIEW2_COOKIE_SAME_SITE_KIND same_site = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE;

    (void)iface;
    if (!cookie_param || !cookie) return E_POINTER;
    *cookie = NULL;
    ICoreWebView2Cookie_get_Name( cookie_param, &name );
    ICoreWebView2Cookie_get_Value( cookie_param, &value );
    ICoreWebView2Cookie_get_Domain( cookie_param, &domain );
    ICoreWebView2Cookie_get_Path( cookie_param, &path );
    ICoreWebView2Cookie_get_Expires( cookie_param, &expires );
    ICoreWebView2Cookie_get_IsHttpOnly( cookie_param, &http_only );
    ICoreWebView2Cookie_get_IsSecure( cookie_param, &secure );
    ICoreWebView2Cookie_get_SameSite( cookie_param, &same_site );
    copy = cookie_create( name, value, domain, path );
    CoTaskMemFree( name );
    CoTaskMemFree( value );
    CoTaskMemFree( domain );
    CoTaskMemFree( path );
    if (!copy) return E_OUTOFMEMORY;
    ICoreWebView2Cookie_put_Expires( copy, expires );
    ICoreWebView2Cookie_put_IsHttpOnly( copy, http_only );
    ICoreWebView2Cookie_put_IsSecure( copy, secure );
    ICoreWebView2Cookie_put_SameSite( copy, same_site );
    *cookie = copy;
    return S_OK;
}

static WCHAR *cookie_build_url( LPCWSTR domain, LPCWSTR path )
{
    const WCHAR *host = domain ? domain : L"";
    WCHAR *url;
    size_t len;

    while (*host == '.') host++;
    if (!*host) host = L"localhost";
    if (!path || !*path) path = L"/";
    len = wcslen( host ) + wcslen( path ) + wcslen( L"https://" ) + 2;
    if (!(url = malloc( len * sizeof(WCHAR) ))) return NULL;
    swprintf( url, len, L"https://%ls%ls", host, path[0] == '/' ? path : L"/" );
    if (path[0] != '/') { wcscat( url, path ); }
    return url;
}

static HRESULT cookie_manager_send_set( struct cookie_manager *manager, ICoreWebView2Cookie *cookie )
{
    struct msg_writer w;
    LPWSTR name = NULL, value = NULL, domain = NULL, path = NULL;
    WCHAR *url;
    double expires = -1.0;
    BOOL http_only = FALSE, secure = FALSE, session = TRUE;
    COREWEBVIEW2_COOKIE_SAME_SITE_KIND same_site = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE;
    char buf[64];
    HRESULT hr;

    if (!cookie) return E_INVALIDARG;
    ICoreWebView2Cookie_get_Name( cookie, &name );
    ICoreWebView2Cookie_get_Value( cookie, &value );
    ICoreWebView2Cookie_get_Domain( cookie, &domain );
    ICoreWebView2Cookie_get_Path( cookie, &path );
    ICoreWebView2Cookie_get_Expires( cookie, &expires );
    ICoreWebView2Cookie_get_IsHttpOnly( cookie, &http_only );
    ICoreWebView2Cookie_get_IsSecure( cookie, &secure );
    ICoreWebView2Cookie_get_IsSession( cookie, &session );
    ICoreWebView2Cookie_get_SameSite( cookie, &same_site );
    url = cookie_build_url( domain, path );
    if (!url)
    {
        CoTaskMemFree( name ); CoTaskMemFree( value ); CoTaskMemFree( domain ); CoTaskMemFree( path );
        return E_OUTOFMEMORY;
    }
    msg_start( &w, WV2_COOKIE_SET, manager->view, 0 );
    msg_add_wstr( &w, url );
    msg_add_wstr( &w, name ? name : L"" );
    msg_add_wstr( &w, value ? value : L"" );
    msg_add_wstr( &w, domain ? domain : L"" );
    msg_add_wstr( &w, path ? path : L"/" );
    msg_add_int( &w, secure );
    msg_add_int( &w, http_only );
    msg_add_int( &w, same_site );
    msg_add_int( &w, session ? 0 : 1 );
    sprintf( buf, "%.6f", expires );
    msg_add_str( &w, buf );
    hr = host_send( manager->host, &w );
    free( url );
    CoTaskMemFree( name ); CoTaskMemFree( value ); CoTaskMemFree( domain ); CoTaskMemFree( path );
    return hr;
}

static HRESULT STDMETHODCALLTYPE cookie_manager_AddOrUpdateCookie( ICoreWebView2CookieManager *iface,
        ICoreWebView2Cookie *cookie )
{
    return cookie_manager_send_set( impl_from_ICoreWebView2CookieManager( iface ), cookie );
}

static void cookie_read_u32( const BYTE **p, const BYTE *end, UINT *value )
{
    if (*p + 4 > end) { *value = 0; *p = end; return; }
    memcpy( value, *p, 4 );
    *p += 4;
}

static void cookie_read_double( const BYTE **p, const BYTE *end, double *value )
{
    if (*p + 8 > end) { *value = 0; *p = end; return; }
    memcpy( value, *p, 8 );
    *p += 8;
}

static WCHAR *cookie_read_string( const BYTE **p, const BYTE *end )
{
    UINT len;
    WCHAR *value;
    const BYTE *start = *p;
    cookie_read_u32( p, end, &len );
    if (len > (UINT)(end - *p)) { *p = end; return wcsdup( L"" ); }
    value = utf8_to_wstr( (const char *)*p, len );
    *p += len;
    (void)start;
    return value ? value : wcsdup( L"" );
}

HRESULT cookie_manager_complete_result( struct host *host, const struct msg *msg )
{
    struct cookie_pending *pending;
    BOOL ok = !!msg_int( msg, 0 );
    ICoreWebView2CookieList *list = NULL;
    ICoreWebView2Cookie **items = NULL;
    UINT count = 0;

    if (ok && msg->count > 1)
    {
        const BYTE *p = (const BYTE *)msg->fields[1];
        const BYTE *end = p + msg->lengths[1];
        UINT i;
        cookie_read_u32( &p, end, &count );
        if (count > 10000) count = 0;
        if (count && !(items = calloc( count, sizeof(*items) ))) return E_OUTOFMEMORY;
        for (i = 0; i < count && p < end; i++)
        {
            WCHAR *name = cookie_read_string( &p, end );
            WCHAR *value = cookie_read_string( &p, end );
            WCHAR *domain = cookie_read_string( &p, end );
            WCHAR *path = cookie_read_string( &p, end );
            UINT flags = 0;
            double expires = -1.0, same_site = 0;
            ICoreWebView2Cookie *cookie = cookie_create( name, value, domain, path );
            free( name ); free( value ); free( domain ); free( path );
            cookie_read_u32( &p, end, &flags );
            cookie_read_double( &p, end, &expires );
            cookie_read_double( &p, end, &same_site );
            if (!cookie)
            {
                UINT j;
                for (j = 0; j < i; j++) ICoreWebView2Cookie_Release( items[j] );
                free( items );
                return E_OUTOFMEMORY;
            }
            {
                struct cookie *c = impl_from_ICoreWebView2Cookie( cookie );
                c->secure = !!(flags & 1);
                c->http_only = !!(flags & 2);
                c->session = !(flags & 4);
                c->expires = (flags & 4) ? expires : -1.0;
                c->same_site = (COREWEBVIEW2_COOKIE_SAME_SITE_KIND)(int)same_site;
            }
            items[i] = cookie;
        }
    }
    list = cookie_list_create( items, count );
    if (items)
    {
        UINT i;
        for (i = 0; i < count; i++) ICoreWebView2Cookie_Release( items[i] );
        free( items );
    }
    LIST_FOR_EACH_ENTRY( pending, &cookie_pending, struct cookie_pending, entry )
    {
        if (pending->req != msg->req || pending->host != host) continue;
        list_remove( &pending->entry );
        ICoreWebView2GetCookiesCompletedHandler_Invoke( (ICoreWebView2GetCookiesCompletedHandler *)pending->handler,
                                                        S_OK, list );
        IUnknown_Release( pending->handler );
        free( pending );
        break;
    }
    if (list) ICoreWebView2CookieList_Release( list );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE cookie_manager_GetCookies( ICoreWebView2CookieManager *iface, LPCWSTR uri,
        ICoreWebView2GetCookiesCompletedHandler *handler )
{
    struct cookie_manager *manager = impl_from_ICoreWebView2CookieManager( iface );
    struct cookie_pending *pending;
    struct msg_writer w;
    HRESULT hr;

    if (!handler) return E_POINTER;
    if (!uri) return E_INVALIDARG;
    if (!(pending = calloc( 1, sizeof(*pending) ))) return E_OUTOFMEMORY;
    pending->host = manager->host;
    pending->req = host_new_request( manager->host );
    pending->handler = (IUnknown *)handler;
    IUnknown_AddRef( pending->handler );
    list_add_tail( &cookie_pending, &pending->entry );
    msg_start( &w, WV2_COOKIE_GET, manager->view, pending->req );
    msg_add_wstr( &w, uri );
    if (FAILED(hr = host_send( manager->host, &w )))
    {
        list_remove( &pending->entry );
        IUnknown_Release( pending->handler );
        free( pending );
    }
    return hr;
}

static HRESULT cookie_manager_send_delete( struct cookie_manager *manager, LPCWSTR url, LPCWSTR name )
{
    struct msg_writer w;
    msg_start( &w, WV2_COOKIE_DELETE, manager->view, 0 );
    msg_add_wstr( &w, url ? url : L"" );
    msg_add_wstr( &w, name ? name : L"" );
    return host_send( manager->host, &w );
}

static HRESULT STDMETHODCALLTYPE cookie_manager_DeleteCookie( ICoreWebView2CookieManager *iface,
        ICoreWebView2Cookie *cookie )
{
    struct cookie_manager *manager = impl_from_ICoreWebView2CookieManager( iface );
    LPWSTR name = NULL, domain = NULL, path = NULL;
    WCHAR *url;
    HRESULT hr;

    if (!cookie) return E_INVALIDARG;
    ICoreWebView2Cookie_get_Name( cookie, &name );
    ICoreWebView2Cookie_get_Domain( cookie, &domain );
    ICoreWebView2Cookie_get_Path( cookie, &path );
    url = cookie_build_url( domain, path );
    if (!url) { CoTaskMemFree( name ); CoTaskMemFree( domain ); CoTaskMemFree( path ); return E_OUTOFMEMORY; }
    hr = cookie_manager_send_delete( manager, url, name );
    free( url );
    CoTaskMemFree( name ); CoTaskMemFree( domain ); CoTaskMemFree( path );
    return hr;
}

static HRESULT STDMETHODCALLTYPE cookie_manager_DeleteCookies( ICoreWebView2CookieManager *iface,
        LPCWSTR name, LPCWSTR uri )
{
    return cookie_manager_send_delete( impl_from_ICoreWebView2CookieManager( iface ), uri, name );
}

static HRESULT STDMETHODCALLTYPE cookie_manager_DeleteCookiesWithDomainAndPath(
        ICoreWebView2CookieManager *iface, LPCWSTR name, LPCWSTR domain, LPCWSTR path )
{
    struct cookie_manager *manager = impl_from_ICoreWebView2CookieManager( iface );
    WCHAR *url = cookie_build_url( domain, path );
    HRESULT hr;
    if (!url) return E_OUTOFMEMORY;
    hr = cookie_manager_send_delete( manager, url, name );
    free( url );
    return hr;
}

static HRESULT STDMETHODCALLTYPE cookie_manager_DeleteAllCookies( ICoreWebView2CookieManager *iface )
{
    return cookie_manager_send_delete( impl_from_ICoreWebView2CookieManager( iface ), L"", L"" );
}

#include "extra_cookie_manager_vtbl.h"

HRESULT cookie_manager_create( struct host *host, UINT view, ICoreWebView2CookieManager **out )
{
    struct cookie_manager *manager;
    if (!out) return E_POINTER;
    if (!(manager = calloc( 1, sizeof(*manager) ))) return E_OUTOFMEMORY;
    manager->ICoreWebView2CookieManager_iface.lpVtbl = &cookie_manager_vtbl;
    manager->ref = 1;
    manager->host = host;
    if (host) host_add_ref( host );
    manager->view = view;
    *out = &manager->ICoreWebView2CookieManager_iface;
    return S_OK;
}

/* PermissionSetting and collection */

struct permission_entry
{
    COREWEBVIEW2_PERMISSION_KIND kind;
    WCHAR *origin;
    COREWEBVIEW2_PERMISSION_STATE state;
};

struct permission_setting
{
    ICoreWebView2PermissionSetting iface;
    LONG ref;
    struct permission_entry entry;
};

static inline struct permission_setting *impl_from_ICoreWebView2PermissionSetting(
        ICoreWebView2PermissionSetting *iface )
{
    return CONTAINING_RECORD( iface, struct permission_setting, iface );
}

IMPLEMENT_UNKNOWN( permission_setting, ICoreWebView2PermissionSetting, { free( object->entry.origin ); },
                   &IID_ICoreWebView2PermissionSetting )

static HRESULT STDMETHODCALLTYPE permission_setting_get_PermissionKind( ICoreWebView2PermissionSetting *iface,
        COREWEBVIEW2_PERMISSION_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PermissionSetting( iface )->entry.kind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permission_setting_get_PermissionOrigin( ICoreWebView2PermissionSetting *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2PermissionSetting( iface )->entry.origin );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE permission_setting_get_PermissionState( ICoreWebView2PermissionSetting *iface,
        COREWEBVIEW2_PERMISSION_STATE *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PermissionSetting( iface )->entry.state;
    return S_OK;
}

#include "extra_permission_setting_vtbl.h"

struct permission_collection
{
    ICoreWebView2PermissionSettingCollectionView iface;
    LONG ref;
    struct permission_entry *entries;
    UINT count;
};

static inline struct permission_collection *impl_from_ICoreWebView2PermissionSettingCollectionView(
        ICoreWebView2PermissionSettingCollectionView *iface )
{
    return CONTAINING_RECORD( iface, struct permission_collection, iface );
}

IMPLEMENT_UNKNOWN( permission_collection, ICoreWebView2PermissionSettingCollectionView,
{
    UINT i;
    for (i = 0; i < object->count; i++) free( object->entries[i].origin );
    free( object->entries );
}, &IID_ICoreWebView2PermissionSettingCollectionView )

static HRESULT STDMETHODCALLTYPE permission_collection_get_Count(
        ICoreWebView2PermissionSettingCollectionView *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PermissionSettingCollectionView( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permission_collection_GetValueAtIndex(
        ICoreWebView2PermissionSettingCollectionView *iface, UINT32 index,
        ICoreWebView2PermissionSetting **setting )
{
    struct permission_collection *coll = impl_from_ICoreWebView2PermissionSettingCollectionView( iface );
    struct permission_setting *s;
    if (!setting) return E_POINTER;
    *setting = NULL;
    if (index >= coll->count) return E_BOUNDS;
    if (!(s = calloc( 1, sizeof(*s) ))) return E_OUTOFMEMORY;
    s->iface.lpVtbl = &permission_setting_vtbl;
    s->ref = 1;
    s->entry.kind = coll->entries[index].kind;
    s->entry.state = coll->entries[index].state;
    s->entry.origin = wcsdup( coll->entries[index].origin ? coll->entries[index].origin : L"" );
    if (!s->entry.origin) { free( s ); return E_OUTOFMEMORY; }
    *setting = &s->iface;
    return S_OK;
}

#include "extra_permission_collection_vtbl.h"

/* BrowserExtensionList */

struct extension_list
{
    ICoreWebView2BrowserExtensionList iface;
    LONG ref;
    ICoreWebView2BrowserExtension **items;
    UINT count;
};

static inline struct extension_list *impl_from_ICoreWebView2BrowserExtensionList(
        ICoreWebView2BrowserExtensionList *iface )
{
    return CONTAINING_RECORD( iface, struct extension_list, iface );
}

IMPLEMENT_UNKNOWN( extension_list, ICoreWebView2BrowserExtensionList,
{
    UINT i;
    for (i = 0; i < object->count; i++)
        if (object->items[i]) ICoreWebView2BrowserExtension_Release( object->items[i] );
    free( object->items );
}, &IID_ICoreWebView2BrowserExtensionList )

static HRESULT STDMETHODCALLTYPE extension_list_get_Count( ICoreWebView2BrowserExtensionList *iface, UINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2BrowserExtensionList( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE extension_list_GetValueAtIndex( ICoreWebView2BrowserExtensionList *iface,
        UINT index, ICoreWebView2BrowserExtension **value )
{
    struct extension_list *list = impl_from_ICoreWebView2BrowserExtensionList( iface );
    if (!value) return E_POINTER;
    *value = NULL;
    if (index >= list->count) return E_BOUNDS;
    *value = list->items[index];
    ICoreWebView2BrowserExtension_AddRef( *value );
    return S_OK;
}

#include "extra_extension_list_vtbl.h"

static HRESULT extension_list_create( ICoreWebView2BrowserExtension **items, UINT count,
        ICoreWebView2BrowserExtensionList **out )
{
    struct extension_list *list;
    UINT i;
    if (!out) return E_POINTER;
    if (!(list = calloc( 1, sizeof(*list) ))) return E_OUTOFMEMORY;
    list->iface.lpVtbl = &extension_list_vtbl;
    list->ref = 1;
    if (count && !(list->items = calloc( count, sizeof(*list->items) )))
    {
        free( list );
        return E_OUTOFMEMORY;
    }
    list->count = count;
    for (i = 0; i < count; i++)
    {
        list->items[i] = items[i];
        ICoreWebView2BrowserExtension_AddRef( list->items[i] );
    }
    *out = &list->iface;
    return S_OK;
}

static const WCHAR *skip_json_ws( const WCHAR *p )
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static WCHAR *manifest_json_string( const WCHAR *json, const WCHAR *key )
{
    size_t key_len = wcslen( key );
    WCHAR *pat;
    const WCHAR *p;
    WCHAR *out = NULL;
    size_t cap = 32, len = 0;

    if (!json || !key || !(pat = malloc( (key_len + 3) * sizeof(WCHAR) ))) return NULL;
    pat[0] = '"';
    memcpy( pat + 1, key, key_len * sizeof(WCHAR) );
    pat[key_len + 1] = '"';
    pat[key_len + 2] = 0;
    p = wcsstr( json, pat );
    while (p)
    {
        const WCHAR *q = skip_json_ws( p + wcslen( pat ) );
        if (*q == ':')
        {
            q = skip_json_ws( q + 1 );
            if (*q == '"')
            {
                q++;
                if (!(out = malloc( cap * sizeof(WCHAR) ))) { free( pat ); return NULL; }
                while (*q && *q != '"')
                {
                    WCHAR ch = *q++;
                    if (ch == '\\' && *q)
                    {
                        WCHAR esc = *q++;
                        switch (esc)
                        {
                        case 'n': ch = '\n'; break;
                        case 'r': ch = '\r'; break;
                        case 't': ch = '\t'; break;
                        case 'u':
                            if (isxdigit( q[0] ) && isxdigit( q[1] ) && isxdigit( q[2] ) && isxdigit( q[3] ))
                            {
                                WCHAR hex[5] = { q[0], q[1], q[2], q[3], 0 };
                                ch = (WCHAR)wcstoul( hex, NULL, 16 );
                                q += 4;
                            }
                            break;
                        default: ch = esc; break;
                        }
                    }
                    if (len + 1 >= cap)
                    {
                        WCHAR *grown;
                        cap *= 2;
                        if (!(grown = realloc( out, cap * sizeof(WCHAR) ))) { free( out ); free( pat ); return NULL; }
                        out = grown;
                    }
                    out[len++] = ch;
                }
                out[len] = 0;
                free( pat );
                return out;
            }
        }
        p = wcsstr( q, pat );
    }
    free( pat );
    return NULL;
}

static WCHAR *read_manifest_json( const WCHAR *folder )
{
    static const WCHAR suffix[] = L"\\manifest.json";
    size_t folder_len = wcslen( folder );
    WCHAR *path, *text = NULL;
    HANDLE file;
    DWORD size, read = 0;
    char *data;

    if (!(path = malloc( (folder_len + sizeof(suffix) + 2) * sizeof(WCHAR) ))) return NULL;
    wcscpy( path, folder );
    if (folder_len && (path[folder_len - 1] == '\\' || path[folder_len - 1] == '/')) path[folder_len - 1] = 0;
    wcscat( path, suffix );
    file = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, NULL );
    free( path );
    if (file == INVALID_HANDLE_VALUE) return NULL;
    size = GetFileSize( file, NULL );
    if (size == INVALID_FILE_SIZE || size > 2 * 1024 * 1024)
    {
        CloseHandle( file );
        return NULL;
    }
    if (!(data = malloc( size + 2 )))
    {
        CloseHandle( file );
        return NULL;
    }
    if (!ReadFile( file, data, size, &read, NULL )) read = 0;
    CloseHandle( file );
    data[read] = 0;
    data[read + 1] = 0;
    if (read >= 3 && (BYTE)data[0] == 0xEF && (BYTE)data[1] == 0xBB && (BYTE)data[2] == 0xBF)
        text = utf8_to_wstr( data + 3, (int)read - 3 );
    else if (read >= 2 && (BYTE)data[0] == 0xFF && (BYTE)data[1] == 0xFE)
    {
        size_t i, wlen = (read - 2) / 2;
        text = malloc( (wlen + 1) * sizeof(WCHAR) );
        if (text)
        {
            for (i = 0; i < wlen; i++)
                text[i] = (WCHAR)((BYTE)data[2 + i * 2] | ((BYTE)data[3 + i * 2] << 8));
            text[wlen] = 0;
        }
    }
    else
        text = utf8_to_wstr( data, (int)read );
    free( data );
    return text;
}

static void extension_make_id( const WCHAR *path, const WCHAR *name, WCHAR id[33] )
{
    char *utf8_path = wstr_to_utf8( path ? path : L"" ), *utf8_name = wstr_to_utf8( name ? name : L"" );
    UINT64 h1 = 1469598103934665603ULL, h2 = 1099511628211ULL;
    const char *s;
    UINT i;

    for (s = utf8_path ? utf8_path : ""; *s; s++) { h1 = (h1 ^ (unsigned char)*s) * 1099511628211ULL; h2 = (h2 ^ ((unsigned char)*s + 0x9e)) * 1099511628211ULL; }
    h1 = (h1 ^ 0xff) * 1099511628211ULL;
    for (s = utf8_name ? utf8_name : ""; *s; s++) { h1 = (h1 ^ (unsigned char)*s) * 1099511628211ULL; h2 = (h2 ^ ((unsigned char)*s + 0x41)) * 1099511628211ULL; }
    for (i = 0; i < 32; i++)
    {
        UINT64 mix = (i & 1) ? h2 : h1;
        mix ^= mix >> (i % 17 + 1);
        mix *= 1099511628211ULL;
        id[i] = (WCHAR)(L'a' + (mix >> (i % 56)) % 16);
    }
    id[32] = 0;
    free( utf8_path );
    free( utf8_name );
}

static WCHAR *extension_default_name( const WCHAR *path )
{
    const WCHAR *base = path, *p;
    WCHAR *out;
    size_t len;
    for (p = path; p && *p; p++)
        if (*p == '\\' || *p == '/') base = p + 1;
    len = wcslen( base );
    while (len && (base[len - 1] == '\\' || base[len - 1] == '/')) len--;
    if (!len) base = L"Extension", len = wcslen( base );
    out = malloc( (len + 1) * sizeof(WCHAR) );
    if (out) { memcpy( out, base, len * sizeof(WCHAR) ); out[len] = 0; }
    return out;
}

/* Profile */

struct profile
{
    ICoreWebView2Profile9 ICoreWebView2Profile9_iface;
    LONG ref;
    struct host *host;
    UINT view;
    WCHAR *name, *path, *download_folder;
    BOOL in_private, password_autosave, general_autofill, deleted;
    COREWEBVIEW2_PREFERRED_COLOR_SCHEME color_scheme;
    COREWEBVIEW2_TRACKING_PREVENTION_LEVEL tracking_level;
    struct permission_entry *permissions;
    UINT permission_count, permission_capacity;
    ICoreWebView2BrowserExtension **extensions;
    UINT extension_count, extension_capacity;
    ICoreWebView2CookieManager *cookie_manager;
    struct event_list deleted_event;
    struct profile_workers *workers;
    BOOL sw_script_apis;
};

static inline struct profile *impl_from_ICoreWebView2Profile9( ICoreWebView2Profile9 *iface )
{
    return CONTAINING_RECORD( iface, struct profile, ICoreWebView2Profile9_iface );
}

static void profile_send_prefs( struct profile *p );

IMPLEMENT_UNKNOWN( profile, ICoreWebView2Profile9,
{
    UINT i;
    if (object->host) host_release( object->host );
    free( object->name );
    free( object->path );
    free( object->download_folder );
    for (i = 0; i < object->permission_count; i++) free( object->permissions[i].origin );
    free( object->permissions );
    for (i = 0; i < object->extension_count; i++)
        if (object->extensions[i]) ICoreWebView2BrowserExtension_Release( object->extensions[i] );
    free( object->extensions );
    if (object->cookie_manager) ICoreWebView2CookieManager_Release( object->cookie_manager );
    profile_workers_destroy( object->workers );
    event_list_clear( &object->deleted_event );
}, &IID_ICoreWebView2Profile, &IID_ICoreWebView2Profile2, &IID_ICoreWebView2Profile3,
   &IID_ICoreWebView2Profile4, &IID_ICoreWebView2Profile5, &IID_ICoreWebView2Profile6,
   &IID_ICoreWebView2Profile7, &IID_ICoreWebView2Profile8, &IID_ICoreWebView2Profile9 )

static HRESULT STDMETHODCALLTYPE profile_get_ProfileName( ICoreWebView2Profile9 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2Profile9( iface )->name );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE profile_get_IsInPrivateModeEnabled( ICoreWebView2Profile9 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Profile9( iface )->in_private;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_get_ProfilePath( ICoreWebView2Profile9 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2Profile9( iface )->path );
    return *value ? S_OK : E_OUTOFMEMORY;
}

/* The folder is kept in a file of the profile: other WebViews and later runs have it too */
static WCHAR *profile_download_folder_file( struct profile *p )
{
    static const WCHAR name[] = L"\\DownloadFolder.txt";
    WCHAR *file;
    size_t len;
    if (p->in_private || !p->path || !*p->path) return NULL;
    len = wcslen( p->path ) + ARRAY_SIZE(name);
    if ((file = malloc( len * sizeof(WCHAR) ))) swprintf( file, len, L"%ls%ls", p->path, name );
    return file;
}

static WCHAR *profile_read_download_folder( struct profile *p )
{
    WCHAR *file = profile_download_folder_file( p ), *folder = NULL;
    HANDLE handle;
    DWORD size, got;

    if (!file) return *p->download_folder ? wcsdup( p->download_folder ) : NULL;
    handle = CreateFileW( file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                          OPEN_EXISTING, 0, NULL );
    free( file );
    if (handle == INVALID_HANDLE_VALUE) return NULL;
    size = GetFileSize( handle, NULL );
    if (size && size <= 65536 && !(size % sizeof(WCHAR)) && (folder = calloc( 1, size + sizeof(WCHAR) )) &&
        (!ReadFile( handle, folder, size, &got, NULL ) || got != size))
    {
        free( folder );
        folder = NULL;
    }
    CloseHandle( handle );
    return folder;
}

static HRESULT STDMETHODCALLTYPE profile_get_DefaultDownloadFolderPath( ICoreWebView2Profile9 *iface, LPWSTR *value )
{
    WCHAR *own;
    if (!value) return E_POINTER;
    *value = NULL;
    if ((own = profile_read_download_folder( impl_from_ICoreWebView2Profile9( iface ) )))
    {
        *value = wcsdup_co( own );
        free( own );
        return *value ? S_OK : E_OUTOFMEMORY;
    }
    return SHGetKnownFolderPath( &FOLDERID_Downloads, KF_FLAG_CREATE, NULL, value );
}

static HRESULT STDMETHODCALLTYPE profile_put_DefaultDownloadFolderPath( ICoreWebView2Profile9 *iface, LPCWSTR value )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    WCHAR *copy, *file;
    HANDLE handle;
    DWORD size, written;
    HRESULT hr = S_OK;

    if (!value || !((((value[0] | 32) >= 'a' && (value[0] | 32) <= 'z') && value[1] == ':' && (value[2] == '\\' || value[2] == '/')) ||
                    (value[0] == '\\' && value[1] == '\\'))) return E_INVALIDARG;
    if (!(copy = wcsdup( value ))) return E_OUTOFMEMORY;
    if ((file = profile_download_folder_file( p )))
    {
        size_t len = wcslen( file ) + 24;
        WCHAR *temp = malloc( len * sizeof(WCHAR) );
        SHCreateDirectoryExW( NULL, p->path, NULL );
        size = wcslen( value ) * sizeof(WCHAR);
        /* moved into place whole: another application may be reading it */
        if (temp) swprintf( temp, len, L"%ls.%x.%x", file, GetCurrentProcessId(), GetCurrentThreadId() );
        handle = temp ? CreateFileW( temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL ) : INVALID_HANDLE_VALUE;
        if (!temp) hr = E_OUTOFMEMORY;
        else if (handle == INVALID_HANDLE_VALUE) hr = HRESULT_FROM_WIN32( GetLastError() );
        else
        {
            if (!WriteFile( handle, value, size, &written, NULL )) hr = HRESULT_FROM_WIN32( GetLastError() );
            CloseHandle( handle );
            if (SUCCEEDED(hr) && !MoveFileExW( temp, file, MOVEFILE_REPLACE_EXISTING ))
                hr = HRESULT_FROM_WIN32( GetLastError() );
            if (FAILED(hr)) DeleteFileW( temp );
        }
        free( temp );
        free( file );
    }
    if (FAILED(hr))
    {
        free( copy );
        return hr;
    }
    free( p->download_folder );
    p->download_folder = copy;
    return hr;
}

static HRESULT STDMETHODCALLTYPE profile_get_PreferredColorScheme( ICoreWebView2Profile9 *iface,
        COREWEBVIEW2_PREFERRED_COLOR_SCHEME *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Profile9( iface )->color_scheme;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_put_PreferredColorScheme( ICoreWebView2Profile9 *iface,
        COREWEBVIEW2_PREFERRED_COLOR_SCHEME value )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    if (value != COREWEBVIEW2_PREFERRED_COLOR_SCHEME_AUTO && value != COREWEBVIEW2_PREFERRED_COLOR_SCHEME_LIGHT &&
        value != COREWEBVIEW2_PREFERRED_COLOR_SCHEME_DARK)
        return E_INVALIDARG;
    p->color_scheme = value;
    profile_send_prefs( p );
    return S_OK;
}

struct clear_pending
{
    struct list entry;
    struct host *host;
    UINT req;
    ICoreWebView2ClearBrowsingDataCompletedHandler *handler;
};

static struct list clear_pending = LIST_INIT( clear_pending );

/* WV2_CLEAR_DATA_DONE */
void profile_clear_complete( struct host *host, const struct msg *msg )
{
    struct clear_pending *pending;

    LIST_FOR_EACH_ENTRY( pending, &clear_pending, struct clear_pending, entry )
    {
        if (pending->req != msg->req || pending->host != host) continue;
        list_remove( &pending->entry );
        ICoreWebView2ClearBrowsingDataCompletedHandler_Invoke( pending->handler, msg_int( msg, 0 ) ? S_OK : E_FAIL );
        ICoreWebView2ClearBrowsingDataCompletedHandler_Release( pending->handler );
        free( pending );
        break;
    }
}

/* Times are seconds since 1970, as WebView2 has them. The engine clears site data origin by
 * origin and has no time range for it: data of the kinds is cleared whatever its age. */
static HRESULT profile_clear( struct profile *p, COREWEBVIEW2_BROWSING_DATA_KINDS kinds, double start, double end,
                              ICoreWebView2ClearBrowsingDataCompletedHandler *handler )
{
    struct clear_pending *pending;
    struct msg_writer w;
    HRESULT hr;

    if (!handler) return E_POINTER;
    if (!p->host || p->deleted)
    {
        CALL_APPLICATION( ICoreWebView2ClearBrowsingDataCompletedHandler_Invoke( handler, p->deleted ? E_FAIL : S_OK ) );
        return S_OK;
    }
    if (!(pending = calloc( 1, sizeof(*pending) ))) return E_OUTOFMEMORY;
    pending->host = p->host;
    pending->req = host_new_request( p->host );
    pending->handler = handler;
    ICoreWebView2ClearBrowsingDataCompletedHandler_AddRef( handler );
    list_add_tail( &clear_pending, &pending->entry );
    msg_start( &w, WV2_CLEAR_BROWSING_DATA, p->view, pending->req );
    msg_add_int( &w, kinds );
    msg_add_int( &w, start >= 0 ? (INT64)(start * 1000) : -1 );
    msg_add_int( &w, end >= 0 ? (INT64)(end * 1000) : -1 );
    if (FAILED(hr = host_send( p->host, &w )))
    {
        list_remove( &pending->entry );
        ICoreWebView2ClearBrowsingDataCompletedHandler_Release( handler );
        free( pending );
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE profile_ClearBrowsingData( ICoreWebView2Profile9 *iface,
        COREWEBVIEW2_BROWSING_DATA_KINDS data_kinds, ICoreWebView2ClearBrowsingDataCompletedHandler *handler )
{
    return profile_clear( impl_from_ICoreWebView2Profile9( iface ), data_kinds, -1, -1, handler );
}

static HRESULT STDMETHODCALLTYPE profile_ClearBrowsingDataInTimeRange( ICoreWebView2Profile9 *iface,
        COREWEBVIEW2_BROWSING_DATA_KINDS data_kinds, double start_time, double end_time,
        ICoreWebView2ClearBrowsingDataCompletedHandler *handler )
{
    if (start_time > end_time) return E_INVALIDARG;
    return profile_clear( impl_from_ICoreWebView2Profile9( iface ), data_kinds, start_time, end_time, handler );
}

static HRESULT STDMETHODCALLTYPE profile_ClearBrowsingDataAll( ICoreWebView2Profile9 *iface,
        ICoreWebView2ClearBrowsingDataCompletedHandler *handler )
{
    return profile_clear( impl_from_ICoreWebView2Profile9( iface ), COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_PROFILE,
                          -1, -1, handler );
}

static HRESULT STDMETHODCALLTYPE profile_get_PreferredTrackingPreventionLevel( ICoreWebView2Profile9 *iface,
        COREWEBVIEW2_TRACKING_PREVENTION_LEVEL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Profile9( iface )->tracking_level;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_put_PreferredTrackingPreventionLevel( ICoreWebView2Profile9 *iface,
        COREWEBVIEW2_TRACKING_PREVENTION_LEVEL value )
{
    impl_from_ICoreWebView2Profile9( iface )->tracking_level = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_SetPermissionState( ICoreWebView2Profile9 *iface,
        COREWEBVIEW2_PERMISSION_KIND kind, LPCWSTR origin, COREWEBVIEW2_PERMISSION_STATE state,
        ICoreWebView2SetPermissionStateCompletedHandler *handler )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    UINT i;

    if (!origin) return E_INVALIDARG;
    for (i = 0; i < p->permission_count; i++)
    {
        if (p->permissions[i].kind == kind && !wcscmp( p->permissions[i].origin, origin ))
        {
            p->permissions[i].state = state;
            goto done;
        }
    }
    if (p->permission_count == p->permission_capacity)
    {
        UINT capacity = p->permission_capacity ? p->permission_capacity * 2 : 4;
        struct permission_entry *grown = realloc( p->permissions, capacity * sizeof(*grown) );
        if (!grown) return E_OUTOFMEMORY;
        p->permissions = grown;
        p->permission_capacity = capacity;
    }
    p->permissions[p->permission_count].kind = kind;
    p->permissions[p->permission_count].state = state;
    p->permissions[p->permission_count].origin = wcsdup( origin );
    if (!p->permissions[p->permission_count].origin) return E_OUTOFMEMORY;
    p->permission_count++;
done:
    if (handler)
    {
        ICoreWebView2SetPermissionStateCompletedHandler_AddRef( handler );
        CALL_APPLICATION( ICoreWebView2SetPermissionStateCompletedHandler_Invoke( handler, S_OK ) );
        ICoreWebView2SetPermissionStateCompletedHandler_Release( handler );
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_GetNonDefaultPermissionSettings( ICoreWebView2Profile9 *iface,
        ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler *handler )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    struct permission_collection *coll;
    UINT i;

    if (!handler) return E_POINTER;
    if (!(coll = calloc( 1, sizeof(*coll) ))) return E_OUTOFMEMORY;
    coll->iface.lpVtbl = &permission_collection_vtbl;
    coll->ref = 1;
    coll->count = p->permission_count;
    if (coll->count && !(coll->entries = calloc( coll->count, sizeof(*coll->entries) )))
    {
        free( coll );
        return E_OUTOFMEMORY;
    }
    for (i = 0; i < coll->count; i++)
    {
        coll->entries[i] = p->permissions[i];
        coll->entries[i].origin = wcsdup( p->permissions[i].origin );
        if (!coll->entries[i].origin)
        {
            ICoreWebView2PermissionSettingCollectionView_Release( &coll->iface );
            return E_OUTOFMEMORY;
        }
    }
    ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler_AddRef( handler );
    CALL_APPLICATION( ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler_Invoke( handler, S_OK, &coll->iface ) );
    ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler_Release( handler );
    ICoreWebView2PermissionSettingCollectionView_Release( &coll->iface );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_get_CookieManager( ICoreWebView2Profile9 *iface,
        ICoreWebView2CookieManager **cookie_manager )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    if (!cookie_manager) return E_POINTER;
    if (!p->cookie_manager)
    {
        HRESULT hr = cookie_manager_create( p->host, p->view, &p->cookie_manager );
        if (FAILED(hr)) return hr;
    }
    *cookie_manager = p->cookie_manager;
    ICoreWebView2CookieManager_AddRef( *cookie_manager );
    return S_OK;
}

/* The engine applies these to every WebView2 of the profile */
static void profile_send_prefs( struct profile *p )
{
    struct msg_writer w;
    if (!p->host) return;
    msg_start( &w, WV2_SET_PROFILE_PREFS, p->view, 0 );
    msg_add_int( &w, p->password_autosave );
    msg_add_int( &w, p->general_autofill );
    msg_add_int( &w, p->color_scheme == COREWEBVIEW2_PREFERRED_COLOR_SCHEME_LIGHT ? 1 :
                     p->color_scheme == COREWEBVIEW2_PREFERRED_COLOR_SCHEME_DARK ? 2 : 0 );
    host_send( p->host, &w );
}

static HRESULT STDMETHODCALLTYPE profile_get_IsPasswordAutosaveEnabled( ICoreWebView2Profile9 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Profile9( iface )->password_autosave;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_put_IsPasswordAutosaveEnabled( ICoreWebView2Profile9 *iface, BOOL value )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    p->password_autosave = !!value;
    profile_send_prefs( p );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_get_IsGeneralAutofillEnabled( ICoreWebView2Profile9 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Profile9( iface )->general_autofill;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_put_IsGeneralAutofillEnabled( ICoreWebView2Profile9 *iface, BOOL value )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    p->general_autofill = !!value;
    profile_send_prefs( p );
    return S_OK;
}

static void profile_extension_marker_dir( struct profile *p, WCHAR **dir_out )
{
    size_t len;
    WCHAR *dir;
    *dir_out = NULL;
    if (p->in_private || !p->path || !*p->path) return;
    len = wcslen( p->path ) + wcslen( L"\\Extensions" ) + 1;
    if (!(dir = malloc( len * sizeof(WCHAR) ))) return;
    swprintf( dir, len, L"%ls\\Extensions", p->path );
    SHCreateDirectoryExW( NULL, dir, NULL );
    *dir_out = dir;
}

static HRESULT profile_add_extension_internal( struct profile *p, const WCHAR *path, BOOL enabled,
        BOOL persist, ICoreWebView2BrowserExtension **out )
{
    WCHAR *manifest_text = NULL, *name = NULL, *marker = NULL, *dir = NULL;
    WCHAR id_buf[33];
    ICoreWebView2BrowserExtension *ext = NULL;
    UINT i;
    HRESULT hr = S_OK;

    if (out) *out = NULL;
    if (!path || !*path) return E_INVALIDARG;
    if (!(manifest_text = read_manifest_json( path ))) return HRESULT_FROM_WIN32( ERROR_FILE_NOT_FOUND );
    name = manifest_json_string( manifest_text, L"name" );
    if (!name || !*name) { free( name ); name = extension_default_name( path ); }
    extension_make_id( path, name ? name : L"", id_buf );
    for (i = 0; i < p->extension_count; i++)
    {
        LPWSTR existing_id = NULL;
        if (!p->extensions[i] || browser_extension_is_removed( p->extensions[i] )) continue;
        if (SUCCEEDED(ICoreWebView2BrowserExtension_get_Id( p->extensions[i], &existing_id )) && existing_id)
        {
            BOOL same = !wcscmp( existing_id, id_buf );
            CoTaskMemFree( existing_id );
            if (same)
            {
                ext = p->extensions[i];
                ICoreWebView2BrowserExtension_AddRef( ext );
                goto done;
            }
        }
    }
    if (persist)
    {
        profile_extension_marker_dir( p, &dir );
        if (dir)
        {
            size_t len = wcslen( dir ) + wcslen( id_buf ) + 6;
            if ((marker = malloc( len * sizeof(WCHAR) )))
                swprintf( marker, len, L"%ls\\%ls.txt", dir, id_buf );
        }
    }
    hr = browser_extension_create( p->host, p->view, id_buf, name ? name : L"", enabled, path, marker, &ext );
    free( marker );
    free( dir );
    if (FAILED(hr)) goto done;
    if (p->extension_count == p->extension_capacity)
    {
        UINT capacity = p->extension_capacity ? p->extension_capacity * 2 : 4;
        ICoreWebView2BrowserExtension **grown = realloc( p->extensions, capacity * sizeof(*grown) );
        if (!grown) { hr = E_OUTOFMEMORY; goto done; }
        p->extensions = grown;
        p->extension_capacity = capacity;
    }
    p->extensions[p->extension_count++] = ext;
    ICoreWebView2BrowserExtension_AddRef( ext );
    if (p->host)
    {
        char *unix_path = wine_get_unix_file_name( path );
        struct msg_writer w;
        msg_start( &w, WV2_EXTENSION_ADD, p->view, 0 );
        msg_add_wstr( &w, id_buf );
        msg_add_str( &w, unix_path ? unix_path : "" );
        msg_add_int( &w, enabled );
        host_send( p->host, &w );
        if (unix_path) HeapFree( GetProcessHeap(), 0, unix_path );
    }
done:
    if (out) *out = ext;
    else if (ext) ICoreWebView2BrowserExtension_Release( ext );
    free( name );
    free( manifest_text );
    return hr;
}

static WCHAR *read_utf8_file( const WCHAR *path )
{
    HANDLE file;
    DWORD size, read = 0;
    char *data;
    WCHAR *text;

    file = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, NULL );
    if (file == INVALID_HANDLE_VALUE) return NULL;
    size = GetFileSize( file, NULL );
    if (size == INVALID_FILE_SIZE || size > 262144) { CloseHandle( file ); return NULL; }
    if (!(data = malloc( size + 1 ))) { CloseHandle( file ); return NULL; }
    if (!ReadFile( file, data, size, &read, NULL )) read = 0;
    CloseHandle( file );
    data[read] = 0;
    text = utf8_to_wstr( data, (int)read );
    free( data );
    return text;
}

static void profile_load_extensions( struct profile *p )
{
    WCHAR *dir, *pattern;
    WIN32_FIND_DATAW fd;
    HANDLE find;
    size_t len;

    if (p->in_private || !p->path || !*p->path) return;
    len = wcslen( p->path ) + wcslen( L"\\Extensions" ) + 1;
    if (!(dir = malloc( len * sizeof(WCHAR) ))) return;
    swprintf( dir, len, L"%ls\\Extensions", p->path );
    len = wcslen( dir ) + wcslen( L"\\*.txt" ) + 1;
    if (!(pattern = malloc( len * sizeof(WCHAR) )))
    {
        free( dir );
        return;
    }
    swprintf( pattern, len, L"%ls\\*.txt", dir );
    find = FindFirstFileW( pattern, &fd );
    if (find != INVALID_HANDLE_VALUE)
    {
        do
        {
            WCHAR *marker, *text, *newline;
            BOOL enabled = TRUE;
            size_t file_len;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            file_len = wcslen( dir ) + wcslen( fd.cFileName ) + 2;
            if (!(marker = malloc( file_len * sizeof(WCHAR) ))) continue;
            swprintf( marker, file_len, L"%ls\\%ls", dir, fd.cFileName );
            text = read_utf8_file( marker );
            free( marker );
            if (!text) continue;
            if ((newline = wcschr( text, L'\n' )))
            {
                *newline = 0;
                enabled = newline[1] != L'0';
            }
            if (*text)
                profile_add_extension_internal( p, text, enabled, FALSE, NULL );
            free( text );
        } while (FindNextFileW( find, &fd ));
        FindClose( find );
    }
    free( pattern );
    free( dir );
}

static HRESULT STDMETHODCALLTYPE profile_AddBrowserExtension( ICoreWebView2Profile9 *iface,
        LPCWSTR path, ICoreWebView2ProfileAddBrowserExtensionCompletedHandler *handler )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    ICoreWebView2BrowserExtension *ext = NULL;
    HRESULT hr;

    if (!handler) return E_POINTER;
    hr = profile_add_extension_internal( p, path, TRUE, TRUE, &ext );
    ICoreWebView2ProfileAddBrowserExtensionCompletedHandler_AddRef( handler );
    CALL_APPLICATION( ICoreWebView2ProfileAddBrowserExtensionCompletedHandler_Invoke( handler,
            SUCCEEDED(hr) ? S_OK : hr, SUCCEEDED(hr) ? ext : NULL ) );
    ICoreWebView2ProfileAddBrowserExtensionCompletedHandler_Release( handler );
    if (ext) ICoreWebView2BrowserExtension_Release( ext );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_GetBrowserExtensions( ICoreWebView2Profile9 *iface,
        ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler *handler )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    ICoreWebView2BrowserExtension **items = NULL;
    ICoreWebView2BrowserExtensionList *list = NULL;
    UINT i, count = 0;
    HRESULT hr = S_OK;

    if (!handler) return E_POINTER;
    for (i = 0; i < p->extension_count; i++)
        if (p->extensions[i] && !browser_extension_is_removed( p->extensions[i] )) count++;
    if (count && !(items = calloc( count, sizeof(*items) ))) hr = E_OUTOFMEMORY;
    else
    {
        UINT j = 0;
        for (i = 0; i < p->extension_count; i++)
            if (p->extensions[i] && !browser_extension_is_removed( p->extensions[i] )) items[j++] = p->extensions[i];
        hr = extension_list_create( items, count, &list );
    }
    free( items );
    ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler_AddRef( handler );
    CALL_APPLICATION( ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler_Invoke( handler, SUCCEEDED(hr) ? S_OK : hr, list ) );
    ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler_Release( handler );
    if (list) ICoreWebView2BrowserExtensionList_Release( list );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_Delete( ICoreWebView2Profile9 *iface )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    if (p->deleted) return S_OK;
    p->deleted = TRUE;
    event_invoke( &p->deleted_event, (IUnknown *)iface, NULL );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_add_Deleted( ICoreWebView2Profile9 *iface,
        ICoreWebView2ProfileDeletedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2Profile9( iface )->deleted_event, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE profile_remove_Deleted( ICoreWebView2Profile9 *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2Profile9( iface )->deleted_event, token );
}

static struct profile_workers *profile_get_workers( struct profile *p )
{
    if (!p->workers) p->workers = profile_workers_create( p->host, p->view, (IUnknown *)&p->ICoreWebView2Profile9_iface );
    return p->workers;
}

static HRESULT STDMETHODCALLTYPE profile_get_AreWebViewScriptApisEnabledForServiceWorkers( ICoreWebView2Profile9 *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Profile9( iface )->sw_script_apis;
    return S_OK;
}

/* applies to service workers that start from now on */
static HRESULT STDMETHODCALLTYPE profile_put_AreWebViewScriptApisEnabledForServiceWorkers( ICoreWebView2Profile9 *iface,
        BOOL value )
{
    struct profile *p = impl_from_ICoreWebView2Profile9( iface );
    struct profile_workers *pw;
    p->sw_script_apis = !!value;
    if (value && (pw = profile_get_workers( p ))) profile_workers_set_script_apis( pw, TRUE );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE profile_get_ServiceWorkerManager( ICoreWebView2Profile9 *iface,
        ICoreWebView2ServiceWorkerManager **value )
{
    struct profile_workers *pw;
    if (!value) return E_POINTER;
    if (!(pw = profile_get_workers( impl_from_ICoreWebView2Profile9( iface ) ))) return E_OUTOFMEMORY;
    return profile_workers_sw_manager( pw, value );
}

static HRESULT STDMETHODCALLTYPE profile_get_SharedWorkerManager( ICoreWebView2Profile9 *iface,
        ICoreWebView2SharedWorkerManager **value )
{
    struct profile_workers *pw;
    if (!value) return E_POINTER;
    if (!(pw = profile_get_workers( impl_from_ICoreWebView2Profile9( iface ) ))) return E_OUTOFMEMORY;
    return profile_workers_shared_manager( pw, value );
}

/* The browser process is gone: what was asked of it fails */
void profile_fail_pending( ICoreWebView2Profile *iface, struct host *host )
{
    const HRESULT hr = HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    struct cookie_pending *cookie, *next_cookie;
    struct clear_pending *clear, *next_clear;

    LIST_FOR_EACH_ENTRY_SAFE( cookie, next_cookie, &cookie_pending, struct cookie_pending, entry )
    {
        if (cookie->host != host) continue;
        list_remove( &cookie->entry );
        CALL_APPLICATION( ICoreWebView2GetCookiesCompletedHandler_Invoke( (ICoreWebView2GetCookiesCompletedHandler *)cookie->handler,
                                                        hr, NULL ) );
        IUnknown_Release( cookie->handler );
        free( cookie );
    }
    LIST_FOR_EACH_ENTRY_SAFE( clear, next_clear, &clear_pending, struct clear_pending, entry )
    {
        if (clear->host != host) continue;
        list_remove( &clear->entry );
        CALL_APPLICATION( ICoreWebView2ClearBrowsingDataCompletedHandler_Invoke( clear->handler, hr ) );
        ICoreWebView2ClearBrowsingDataCompletedHandler_Release( clear->handler );
        free( clear );
    }
    if (iface) profile_workers_fail_pending( impl_from_ICoreWebView2Profile9( (ICoreWebView2Profile9 *)iface )->workers );
}

BOOL profile_worker_message( ICoreWebView2Profile *iface, const struct msg *msg )
{
    if (!iface) return FALSE;
    return profile_workers_message( impl_from_ICoreWebView2Profile9( (ICoreWebView2Profile9 *)iface )->workers, msg );
}

#include "extra_profile_vtbl.h"

HRESULT profile_create( struct host *host, UINT view, const WCHAR *name, const WCHAR *path, BOOL in_private,
        ICoreWebView2Profile **out )
{
    struct profile *p;
    if (!out) return E_POINTER;
    if (!(p = calloc( 1, sizeof(*p) ))) return E_OUTOFMEMORY;
    p->ICoreWebView2Profile9_iface.lpVtbl = &profile_vtbl;
    p->ref = 1;
    p->host = host;
    if (host) host_add_ref( host );
    p->view = view;
    p->name = wcsdup( name && *name ? name : L"Default" );
    p->path = wcsdup( path ? path : L"" );
    p->download_folder = wcsdup( L"" );
    p->in_private = in_private;
    p->general_autofill = TRUE;
    p->color_scheme = COREWEBVIEW2_PREFERRED_COLOR_SCHEME_AUTO;
    p->tracking_level = COREWEBVIEW2_TRACKING_PREVENTION_LEVEL_BALANCED;
    event_list_init( &p->deleted_event );
    if (!p->name || !p->path || !p->download_folder)
    {
        ICoreWebView2Profile9_Release( &p->ICoreWebView2Profile9_iface );
        return E_OUTOFMEMORY;
    }
    profile_load_extensions( p );
    *out = (ICoreWebView2Profile *)&p->ICoreWebView2Profile9_iface;
    return S_OK;
}

/* DevToolsProtocolEventReceivedEventArgs */

struct cdp_event_args
{
    ICoreWebView2DevToolsProtocolEventReceivedEventArgs2 iface;
    LONG ref;
    WCHAR *json;
    WCHAR *session_id;
};

static inline struct cdp_event_args *impl_from_ICoreWebView2DevToolsProtocolEventReceivedEventArgs2(
        ICoreWebView2DevToolsProtocolEventReceivedEventArgs2 *iface )
{
    return CONTAINING_RECORD( iface, struct cdp_event_args, iface );
}

IMPLEMENT_UNKNOWN( cdp_event_args, ICoreWebView2DevToolsProtocolEventReceivedEventArgs2,
{
    free( object->json );
    free( object->session_id );
}, &IID_ICoreWebView2DevToolsProtocolEventReceivedEventArgs,
   &IID_ICoreWebView2DevToolsProtocolEventReceivedEventArgs2 )

static HRESULT STDMETHODCALLTYPE cdp_event_args_get_ParameterObjectAsJson(
        ICoreWebView2DevToolsProtocolEventReceivedEventArgs2 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2DevToolsProtocolEventReceivedEventArgs2( iface )->json );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE cdp_event_args_get_SessionId(
        ICoreWebView2DevToolsProtocolEventReceivedEventArgs2 *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2DevToolsProtocolEventReceivedEventArgs2( iface )->session_id );
    return *value ? S_OK : E_OUTOFMEMORY;
}

#include "extra_cdp_event_args_vtbl.h"

HRESULT cdp_event_args_create( const WCHAR *json, const WCHAR *session_id,
        ICoreWebView2DevToolsProtocolEventReceivedEventArgs **out )
{
    struct cdp_event_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->iface.lpVtbl = &cdp_event_args_vtbl;
    args->ref = 1;
    args->json = wcsdup( json ? json : L"{}" );
    args->session_id = wcsdup( session_id ? session_id : L"" );
    if (!args->json || !args->session_id)
    {
        ICoreWebView2DevToolsProtocolEventReceivedEventArgs2_Release( &args->iface );
        return E_OUTOFMEMORY;
    }
    *out = (ICoreWebView2DevToolsProtocolEventReceivedEventArgs *)&args->iface;
    return S_OK;
}

HRESULT stream_from_bytes( const void *data, UINT len, IStream **out )
{
    HGLOBAL global;
    void *ptr;

    if (!out) return E_POINTER;
    *out = NULL;
    if (!len) return SUCCEEDED(CreateStreamOnHGlobal( NULL, TRUE, out )) ? S_OK : E_OUTOFMEMORY;
    if (!(global = GlobalAlloc( GMEM_MOVEABLE, len ))) return E_OUTOFMEMORY;
    if (!(ptr = GlobalLock( global )))
    {
        GlobalFree( global );
        return E_OUTOFMEMORY;
    }
    memcpy( ptr, data, len );
    GlobalUnlock( global );
    if (FAILED(CreateStreamOnHGlobal( global, TRUE, out )))
    {
        GlobalFree( global );
        return E_OUTOFMEMORY;
    }
    return S_OK;
}
