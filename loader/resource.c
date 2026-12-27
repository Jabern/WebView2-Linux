/*
 * Web resources served by the application: WebResourceRequested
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

/* Headers: "Name: value" lines, as WebView2 takes and gives them */

struct header
{
    struct list entry;
    WCHAR *name, *value;
};

static void headers_parse( struct list *headers, const WCHAR *text )
{
    const WCHAR *line = text, *end, *colon;
    struct header *header;

    while (line && *line)
    {
        if (!(end = wcsstr( line, L"\r\n" ))) end = line + wcslen( line );
        if ((colon = wcschr( line, ':' )) && colon < end && (header = calloc( 1, sizeof(*header) )))
        {
            const WCHAR *value = colon + 1;
            while (value < end && *value == ' ') value++;
            header->name = malloc( (colon - line + 1) * sizeof(WCHAR) );
            header->value = malloc( (end - value + 1) * sizeof(WCHAR) );
            if (header->name && header->value)
            {
                memcpy( header->name, line, (colon - line) * sizeof(WCHAR) );
                header->name[colon - line] = 0;
                memcpy( header->value, value, (end - value) * sizeof(WCHAR) );
                header->value[end - value] = 0;
                list_add_tail( headers, &header->entry );
            }
            else
            {
                free( header->name );
                free( header->value );
                free( header );
            }
        }
        line = *end ? end + 2 : end;
    }
}

static void headers_clear( struct list *headers )
{
    struct header *header, *next;
    LIST_FOR_EACH_ENTRY_SAFE( header, next, headers, struct header, entry )
    {
        list_remove( &header->entry );
        free( header->name );
        free( header->value );
        free( header );
    }
}

static struct header *headers_find( struct list *headers, const WCHAR *name )
{
    struct header *header;
    LIST_FOR_EACH_ENTRY( header, headers, struct header, entry )
        if (!wcsicmp( header->name, name )) return header;
    return NULL;
}

static HRESULT headers_add( struct list *headers, const WCHAR *name, const WCHAR *value )
{
    struct header *header;

    if (!name || !value) return E_INVALIDARG;
    if (!(header = calloc( 1, sizeof(*header) ))) return E_OUTOFMEMORY;
    if (!(header->name = wcsdup( name )) || !(header->value = wcsdup( value )))
    {
        free( header->name );
        free( header );
        return E_OUTOFMEMORY;
    }
    list_add_tail( headers, &header->entry );
    return S_OK;
}

static HRESULT headers_get( struct list *headers, const WCHAR *name, LPWSTR *value )
{
    struct header *header;

    if (!name || !value) return E_POINTER;
    if (!(header = headers_find( headers, name ))) return HRESULT_FROM_WIN32( ERROR_NOT_FOUND );
    *value = wcsdup_co( header->value );
    return *value ? S_OK : E_OUTOFMEMORY;
}

/* Header iterators */

struct headers_iter
{
    ICoreWebView2HttpHeadersCollectionIterator ICoreWebView2HttpHeadersCollectionIterator_iface;
    LONG ref;
    WCHAR **names;
    WCHAR **values;
    UINT count, pos;
};

static inline struct headers_iter *impl_from_ICoreWebView2HttpHeadersCollectionIterator(
        ICoreWebView2HttpHeadersCollectionIterator *iface )
{
    return CONTAINING_RECORD( iface, struct headers_iter, ICoreWebView2HttpHeadersCollectionIterator_iface );
}

IMPLEMENT_UNKNOWN( headers_iter, ICoreWebView2HttpHeadersCollectionIterator,
{
    UINT i;
    for (i = 0; i < object->count; i++)
    {
        free( object->names[i] );
        free( object->values[i] );
    }
    free( object->names );
    free( object->values );
}, &IID_ICoreWebView2HttpHeadersCollectionIterator )

static HRESULT STDMETHODCALLTYPE headers_iter_GetCurrentHeader(
        ICoreWebView2HttpHeadersCollectionIterator *iface, LPWSTR *name, LPWSTR *value )
{
    struct headers_iter *iter = impl_from_ICoreWebView2HttpHeadersCollectionIterator( iface );
    if (!name && !value) return E_POINTER;
    if (iter->pos >= iter->count) return HRESULT_FROM_WIN32( ERROR_NOT_FOUND );
    if (name)
    {
        *name = wcsdup_co( iter->names[iter->pos] );
        if (!*name) return E_OUTOFMEMORY;
    }
    if (value)
    {
        *value = wcsdup_co( iter->values[iter->pos] );
        if (!*value)
        {
            if (name) { CoTaskMemFree( *name ); *name = NULL; }
            return E_OUTOFMEMORY;
        }
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE headers_iter_get_HasCurrentHeader(
        ICoreWebView2HttpHeadersCollectionIterator *iface, BOOL *has_current )
{
    struct headers_iter *iter = impl_from_ICoreWebView2HttpHeadersCollectionIterator( iface );
    if (!has_current) return E_POINTER;
    *has_current = iter->pos < iter->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE headers_iter_MoveNext(
        ICoreWebView2HttpHeadersCollectionIterator *iface, BOOL *has_next )
{
    struct headers_iter *iter = impl_from_ICoreWebView2HttpHeadersCollectionIterator( iface );
    if (iter->pos < iter->count) iter->pos++;
    if (has_next) *has_next = iter->pos < iter->count;
    return S_OK;
}

#include "resource_headers_iter_vtbl.h"

static HRESULT headers_iter_create( struct list *headers, const WCHAR *filter_name,
                                    ICoreWebView2HttpHeadersCollectionIterator **out )
{
    struct headers_iter *iter;
    struct header *header;
    UINT count = 0, i = 0;

    if (!out) return E_POINTER;
    LIST_FOR_EACH_ENTRY( header, headers, struct header, entry )
        if (!filter_name || !wcsicmp( header->name, filter_name )) count++;
    if (!(iter = calloc( 1, sizeof(*iter) ))) return E_OUTOFMEMORY;
    iter->ICoreWebView2HttpHeadersCollectionIterator_iface.lpVtbl = &headers_iter_vtbl;
    iter->ref = 1;
    if (count)
    {
        iter->names = calloc( count, sizeof(*iter->names) );
        iter->values = calloc( count, sizeof(*iter->values) );
        if (!iter->names || !iter->values)
        {
            ICoreWebView2HttpHeadersCollectionIterator_Release( &iter->ICoreWebView2HttpHeadersCollectionIterator_iface );
            return E_OUTOFMEMORY;
        }
        LIST_FOR_EACH_ENTRY( header, headers, struct header, entry )
        {
            if (filter_name && wcsicmp( header->name, filter_name )) continue;
            iter->names[i] = wcsdup( header->name );
            iter->values[i] = wcsdup( header->value );
            if (!iter->names[i] || !iter->values[i])
            {
                ICoreWebView2HttpHeadersCollectionIterator_Release( &iter->ICoreWebView2HttpHeadersCollectionIterator_iface );
                return E_OUTOFMEMORY;
            }
            i++;
        }
        iter->count = count;
    }
    *out = &iter->ICoreWebView2HttpHeadersCollectionIterator_iface;
    return S_OK;
}

/* Request headers */

struct request_headers
{
    ICoreWebView2HttpRequestHeaders ICoreWebView2HttpRequestHeaders_iface;
    LONG ref;
    struct list headers;
};

static inline struct request_headers *impl_from_ICoreWebView2HttpRequestHeaders( ICoreWebView2HttpRequestHeaders *iface )
{
    return CONTAINING_RECORD( iface, struct request_headers, ICoreWebView2HttpRequestHeaders_iface );
}

IMPLEMENT_UNKNOWN( request_headers, ICoreWebView2HttpRequestHeaders, { headers_clear( &object->headers ); },
                   &IID_ICoreWebView2HttpRequestHeaders )

static HRESULT STDMETHODCALLTYPE request_headers_GetHeader( ICoreWebView2HttpRequestHeaders *iface, LPCWSTR name,
        LPWSTR *value )
{
    return headers_get( &impl_from_ICoreWebView2HttpRequestHeaders( iface )->headers, name, value );
}

static HRESULT STDMETHODCALLTYPE request_headers_Contains( ICoreWebView2HttpRequestHeaders *iface, LPCWSTR name,
        BOOL *value )
{
    if (!name || !value) return E_POINTER;
    *value = !!headers_find( &impl_from_ICoreWebView2HttpRequestHeaders( iface )->headers, name );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE request_headers_SetHeader( ICoreWebView2HttpRequestHeaders *iface, LPCWSTR name,
        LPCWSTR value )
{
    struct request_headers *headers = impl_from_ICoreWebView2HttpRequestHeaders( iface );
    struct header *header;

    if (!name || !value) return E_INVALIDARG;
    if (!(header = headers_find( &headers->headers, name ))) return headers_add( &headers->headers, name, value );
    free( header->value );
    return (header->value = wcsdup( value )) ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE request_headers_RemoveHeader( ICoreWebView2HttpRequestHeaders *iface, LPCWSTR name )
{
    struct request_headers *headers = impl_from_ICoreWebView2HttpRequestHeaders( iface );
    struct header *header;

    if (!name) return E_INVALIDARG;
    if (!(header = headers_find( &headers->headers, name ))) return S_OK;
    list_remove( &header->entry );
    free( header->name );
    free( header->value );
    free( header );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE request_headers_GetHeaders( ICoreWebView2HttpRequestHeaders *iface, LPCWSTR name,
        ICoreWebView2HttpHeadersCollectionIterator **iterator )
{
    struct request_headers *headers = impl_from_ICoreWebView2HttpRequestHeaders( iface );
    if (!name || !iterator) return !iterator ? E_POINTER : E_INVALIDARG;
    return headers_iter_create( &headers->headers, name, iterator );
}

static HRESULT STDMETHODCALLTYPE request_headers_GetIterator( ICoreWebView2HttpRequestHeaders *iface,
        ICoreWebView2HttpHeadersCollectionIterator **iterator )
{
    struct request_headers *headers = impl_from_ICoreWebView2HttpRequestHeaders( iface );
    return headers_iter_create( &headers->headers, NULL, iterator );
}

#include "resource_request_headers_vtbl.h"

HRESULT web_request_headers_create_empty( ICoreWebView2HttpRequestHeaders **out )
{
    struct request_headers *headers;
    if (!out) return E_POINTER;
    if (!(headers = calloc( 1, sizeof(*headers) ))) return E_OUTOFMEMORY;
    headers->ICoreWebView2HttpRequestHeaders_iface.lpVtbl = &request_headers_vtbl;
    headers->ref = 1;
    list_init( &headers->headers );
    *out = &headers->ICoreWebView2HttpRequestHeaders_iface;
    return S_OK;
}

/* Request */

struct request
{
    ICoreWebView2WebResourceRequest ICoreWebView2WebResourceRequest_iface;
    LONG ref;
    WCHAR *uri, *method;
    IStream *content;
    BOOL content_set;    /* by the application */
    struct request_headers *headers;
};

static inline struct request *impl_from_ICoreWebView2WebResourceRequest( ICoreWebView2WebResourceRequest *iface )
{
    return CONTAINING_RECORD( iface, struct request, ICoreWebView2WebResourceRequest_iface );
}

IMPLEMENT_UNKNOWN( request, ICoreWebView2WebResourceRequest,
{
    free( object->uri );
    free( object->method );
    if (object->content) IStream_Release( object->content );
    ICoreWebView2HttpRequestHeaders_Release( &object->headers->ICoreWebView2HttpRequestHeaders_iface );
}, &IID_ICoreWebView2WebResourceRequest )

static HRESULT STDMETHODCALLTYPE request_get_Uri( ICoreWebView2WebResourceRequest *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2WebResourceRequest( iface )->uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE request_put_Uri( ICoreWebView2WebResourceRequest *iface, LPCWSTR value )
{
    struct request *request = impl_from_ICoreWebView2WebResourceRequest( iface );
    WCHAR *uri;

    if (!value || !(uri = wcsdup( value ))) return E_INVALIDARG;
    free( request->uri );
    request->uri = uri;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE request_put_Method( ICoreWebView2WebResourceRequest *iface, LPCWSTR value )
{
    struct request *request = impl_from_ICoreWebView2WebResourceRequest( iface );
    WCHAR *method = value ? wcsdup( value ) : NULL;
    if (!method) return E_INVALIDARG;
    free( request->method );
    request->method = method;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE request_put_Content( ICoreWebView2WebResourceRequest *iface, IStream *value )
{
    struct request *request = impl_from_ICoreWebView2WebResourceRequest( iface );
    if (value) IStream_AddRef( value );
    if (request->content) IStream_Release( request->content );
    request->content = value;
    request->content_set = TRUE;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE request_get_Method( ICoreWebView2WebResourceRequest *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2WebResourceRequest( iface )->method );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE request_get_Content( ICoreWebView2WebResourceRequest *iface, IStream **value )
{
    struct request *request = impl_from_ICoreWebView2WebResourceRequest( iface );
    if (!value) return E_POINTER;
    if ((*value = request->content)) IStream_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE request_get_Headers( ICoreWebView2WebResourceRequest *iface,
        ICoreWebView2HttpRequestHeaders **value )
{
    struct request *request = impl_from_ICoreWebView2WebResourceRequest( iface );
    if (!value) return E_POINTER;
    *value = &request->headers->ICoreWebView2HttpRequestHeaders_iface;
    ICoreWebView2HttpRequestHeaders_AddRef( *value );
    return S_OK;
}

#include "resource_request_vtbl.h"

HRESULT web_resource_request_create( LPCWSTR uri, LPCWSTR method, IStream *content, LPCWSTR headers,
                                     ICoreWebView2WebResourceRequest **out )
{
    struct request *request;

    if (!uri || !method || !out) return E_POINTER;
    if (!(request = calloc( 1, sizeof(*request) ))) return E_OUTOFMEMORY;
    if (!(request->headers = calloc( 1, sizeof(*request->headers) )) ||
        !(request->uri = wcsdup( uri )) || !(request->method = wcsdup( method )))
    {
        free( request->headers );
        free( request->uri );
        free( request->method );
        free( request );
        return E_OUTOFMEMORY;
    }
    request->ICoreWebView2WebResourceRequest_iface.lpVtbl = &request_vtbl;
    request->headers->ICoreWebView2HttpRequestHeaders_iface.lpVtbl = &request_headers_vtbl;
    request->ref = 1;
    request->headers->ref = 1;
    list_init( &request->headers->headers );
    if (headers) headers_parse( &request->headers->headers, headers );
    if ((request->content = content)) IStream_AddRef( content );
    *out = &request->ICoreWebView2WebResourceRequest_iface;
    return S_OK;
}

HRESULT web_resource_request_get_details( ICoreWebView2WebResourceRequest *iface, WCHAR **uri,
        WCHAR **method, WCHAR **headers_text, IStream **content )
{
    struct request *request;
    struct header *header;
    WCHAR *text = NULL;
    char *name, *value;
    size_t text_len = 0, add;
    ULONG count;

    if (!iface) return E_INVALIDARG;
    request = impl_from_ICoreWebView2WebResourceRequest( iface );
    if (uri) *uri = wcsdup( request->uri ? request->uri : L"" );
    if (method) *method = wcsdup( request->method ? request->method : L"" );
    if (content)
    {
        *content = request->content;
        if (*content) IStream_AddRef( *content );
    }
    if (headers_text)
    {
        LIST_FOR_EACH_ENTRY( header, &request->headers->headers, struct header, entry )
        {
            name = wstr_to_utf8( header->name );
            value = wstr_to_utf8( header->value );
            if (!name || !value) { free( name ); free( value ); continue; }
            add = strlen( name ) + strlen( value ) + 4;
            text = realloc( text, (text_len + strlen( name ) + strlen( value ) + 5) * sizeof(WCHAR) );
            if (!text) { free( name ); free( value ); return E_OUTOFMEMORY; }
            count = MultiByteToWideChar( CP_UTF8, 0, name, -1, text + text_len, strlen( name ) + 1 ) - 1;
            text_len += count;
            text[text_len++] = ':';
            text[text_len++] = ' ';
            count = MultiByteToWideChar( CP_UTF8, 0, value, -1, text + text_len, strlen( value ) + 1 ) - 1;
            text_len += count;
            text[text_len++] = '\r';
            text[text_len++] = '\n';
            text[text_len] = 0;
            (void)add;
            free( name );
            free( value );
        }
        if (!text)
        {
            if (!(text = calloc( 1, sizeof(WCHAR) ))) return E_OUTOFMEMORY;
        }
        *headers_text = text;
    }
    return S_OK;
}

/* Response headers */

struct response_headers
{
    ICoreWebView2HttpResponseHeaders ICoreWebView2HttpResponseHeaders_iface;
    LONG ref;
    struct list headers;
};

static inline struct response_headers *impl_from_ICoreWebView2HttpResponseHeaders( ICoreWebView2HttpResponseHeaders *iface )
{
    return CONTAINING_RECORD( iface, struct response_headers, ICoreWebView2HttpResponseHeaders_iface );
}

IMPLEMENT_UNKNOWN( response_headers, ICoreWebView2HttpResponseHeaders, { headers_clear( &object->headers ); },
                   &IID_ICoreWebView2HttpResponseHeaders )

static HRESULT STDMETHODCALLTYPE response_headers_AppendHeader( ICoreWebView2HttpResponseHeaders *iface, LPCWSTR name,
        LPCWSTR value )
{
    return headers_add( &impl_from_ICoreWebView2HttpResponseHeaders( iface )->headers, name, value );
}

static HRESULT STDMETHODCALLTYPE response_headers_Contains( ICoreWebView2HttpResponseHeaders *iface, LPCWSTR name,
        BOOL *value )
{
    if (!name || !value) return E_POINTER;
    *value = !!headers_find( &impl_from_ICoreWebView2HttpResponseHeaders( iface )->headers, name );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE response_headers_GetHeader( ICoreWebView2HttpResponseHeaders *iface, LPCWSTR name,
        LPWSTR *value )
{
    return headers_get( &impl_from_ICoreWebView2HttpResponseHeaders( iface )->headers, name, value );
}

static HRESULT STDMETHODCALLTYPE response_headers_GetHeaders( ICoreWebView2HttpResponseHeaders *iface, LPCWSTR name,
        ICoreWebView2HttpHeadersCollectionIterator **iterator )
{
    struct response_headers *headers = impl_from_ICoreWebView2HttpResponseHeaders( iface );
    if (!name || !iterator) return !iterator ? E_POINTER : E_INVALIDARG;
    return headers_iter_create( &headers->headers, name, iterator );
}

static HRESULT STDMETHODCALLTYPE response_headers_GetIterator( ICoreWebView2HttpResponseHeaders *iface,
        ICoreWebView2HttpHeadersCollectionIterator **iterator )
{
    struct response_headers *headers = impl_from_ICoreWebView2HttpResponseHeaders( iface );
    return headers_iter_create( &headers->headers, NULL, iterator );
}

#include "resource_response_headers_vtbl.h"

HRESULT web_response_headers_create( LPCWSTR text, ICoreWebView2HttpResponseHeaders **out )
{
    struct response_headers *headers;
    if (!out) return E_POINTER;
    if (!(headers = calloc( 1, sizeof(*headers) ))) return E_OUTOFMEMORY;
    headers->ICoreWebView2HttpResponseHeaders_iface.lpVtbl = &response_headers_vtbl;
    headers->ref = 1;
    list_init( &headers->headers );
    if (text) headers_parse( &headers->headers, text );
    *out = &headers->ICoreWebView2HttpResponseHeaders_iface;
    return S_OK;
}

/* Response */

struct response
{
    ICoreWebView2WebResourceResponse ICoreWebView2WebResourceResponse_iface;
    LONG ref;
    IStream *content;
    int status;
    WCHAR *reason;
    struct response_headers *headers;
};

static inline struct response *impl_from_ICoreWebView2WebResourceResponse( ICoreWebView2WebResourceResponse *iface )
{
    return CONTAINING_RECORD( iface, struct response, ICoreWebView2WebResourceResponse_iface );
}

IMPLEMENT_UNKNOWN( response, ICoreWebView2WebResourceResponse,
{
    if (object->content) IStream_Release( object->content );
    free( object->reason );
    ICoreWebView2HttpResponseHeaders_Release( &object->headers->ICoreWebView2HttpResponseHeaders_iface );
}, &IID_ICoreWebView2WebResourceResponse )

static HRESULT STDMETHODCALLTYPE response_get_Content( ICoreWebView2WebResourceResponse *iface, IStream **value )
{
    struct response *response = impl_from_ICoreWebView2WebResourceResponse( iface );
    if (!value) return E_POINTER;
    if ((*value = response->content)) IStream_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE response_put_Content( ICoreWebView2WebResourceResponse *iface, IStream *value )
{
    struct response *response = impl_from_ICoreWebView2WebResourceResponse( iface );
    if (value) IStream_AddRef( value );
    if (response->content) IStream_Release( response->content );
    response->content = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE response_get_Headers( ICoreWebView2WebResourceResponse *iface,
        ICoreWebView2HttpResponseHeaders **value )
{
    struct response *response = impl_from_ICoreWebView2WebResourceResponse( iface );
    if (!value) return E_POINTER;
    *value = &response->headers->ICoreWebView2HttpResponseHeaders_iface;
    ICoreWebView2HttpResponseHeaders_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE response_get_StatusCode( ICoreWebView2WebResourceResponse *iface, int *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WebResourceResponse( iface )->status;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE response_put_StatusCode( ICoreWebView2WebResourceResponse *iface, int value )
{
    impl_from_ICoreWebView2WebResourceResponse( iface )->status = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE response_get_ReasonPhrase( ICoreWebView2WebResourceResponse *iface, LPWSTR *value )
{
    struct response *response = impl_from_ICoreWebView2WebResourceResponse( iface );
    if (!value) return E_POINTER;
    *value = wcsdup_co( response->reason ? response->reason : L"" );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE response_put_ReasonPhrase( ICoreWebView2WebResourceResponse *iface, LPCWSTR value )
{
    struct response *response = impl_from_ICoreWebView2WebResourceResponse( iface );
    WCHAR *reason = value ? wcsdup( value ) : NULL;

    if (value && !reason) return E_OUTOFMEMORY;
    free( response->reason );
    response->reason = reason;
    return S_OK;
}

#include "resource_response_vtbl.h"

HRESULT web_resource_response_create( IStream *content, int status, const WCHAR *reason, const WCHAR *headers,
                                      ICoreWebView2WebResourceResponse **out )
{
    struct response *response;

    if (!(response = calloc( 1, sizeof(*response) ))) return E_OUTOFMEMORY;
    if (!(response->headers = calloc( 1, sizeof(*response->headers) )))
    {
        free( response );
        return E_OUTOFMEMORY;
    }
    response->headers->ICoreWebView2HttpResponseHeaders_iface.lpVtbl = &response_headers_vtbl;
    response->headers->ref = 1;
    list_init( &response->headers->headers );
    if (headers) headers_parse( &response->headers->headers, headers );
    response->ICoreWebView2WebResourceResponse_iface.lpVtbl = &response_vtbl;
    response->ref = 1;
    if ((response->content = content)) IStream_AddRef( content );
    response->status = status;
    response->reason = reason ? wcsdup( reason ) : NULL;
    *out = &response->ICoreWebView2WebResourceResponse_iface;
    return S_OK;
}

/* Adds all of a stream to a message as one field, empty without a stream */
static void stream_write( IStream *content, struct msg_writer *w )
{
    IErrorInfo *record = error_record_take();   /* the stream may be the application's */
    char *body = NULL;
    size_t body_size = 0, capacity = 0;
    ULONG read;

    if (content)
    {
        LARGE_INTEGER zero = {0};
        HRESULT seek_hr = IStream_Seek( content, zero, STREAM_SEEK_SET, NULL );
        TRACE( "seek to start: %#lx\n", seek_hr );
        for (;;)
        {
            if (body_size + 65536 > capacity)
            {
                char *grown = realloc( body, capacity = capacity ? capacity * 2 : 65536 * 4 );
                if (!grown) break;
                body = grown;
            }
            if (FAILED(IStream_Read( content, body + body_size, 65536, &read )) || !read) break;
            body_size += read;
        }
    }
    TRACE( "body: %lu bytes\n", (unsigned long)body_size );
    msg_add( w, body, body_size );
    free( body );
    error_record_put_back( record );
}

/* Status, reason, headers and the whole content, for the host. */
void web_resource_response_write( ICoreWebView2WebResourceResponse *iface, struct msg_writer *w )
{
    struct response *response = impl_from_ICoreWebView2WebResourceResponse( iface );
    struct header *header;
    char *text = NULL, *str;
    size_t text_size = 0;

    msg_add_int( w, response->status );
    str = wstr_to_utf8( response->reason ? response->reason : L"" );
    msg_add_str( w, str );
    free( str );

    LIST_FOR_EACH_ENTRY( header, &response->headers->headers, struct header, entry )
    {
        char *name = wstr_to_utf8( header->name ), *value = wstr_to_utf8( header->value );
        size_t add = (name ? strlen( name ) : 0) + (value ? strlen( value ) : 0) + 4;
        char *grown = realloc( text, text_size + add + 1 );
        if (grown && name && value)
        {
            text = grown;
            text_size += sprintf( text + text_size, "%s: %s\r\n", name, value );
        }
        else if (grown) text = grown;
        free( name );
        free( value );
    }
    TRACE( "headers: %s\n", text ? text : "" );
    msg_add( w, text, text_size );
    free( text );

    stream_write( response->content, w );
}

void web_resource_request_write_content( ICoreWebView2WebResourceRequest *iface, struct msg_writer *w )
{
    struct request *request = impl_from_ICoreWebView2WebResourceRequest( iface );

    msg_add_int( w, request->content_set );
    if (request->content_set) stream_write( request->content, w );
}

/* WebResourceRequested arguments */

struct resource_args
{
    ICoreWebView2WebResourceRequestedEventArgs2 ICoreWebView2WebResourceRequestedEventArgs2_iface;
    LONG ref;
    struct request *request;
    ICoreWebView2WebResourceResponse *response;
    COREWEBVIEW2_WEB_RESOURCE_CONTEXT context_kind;
    struct completion completion;
    void (*done)( void *, ICoreWebView2WebResourceResponse *, ICoreWebView2WebResourceRequest * );
    void *context;
};

static inline struct resource_args *impl_from_ICoreWebView2WebResourceRequestedEventArgs2(
        ICoreWebView2WebResourceRequestedEventArgs2 *iface )
{
    return CONTAINING_RECORD( iface, struct resource_args, ICoreWebView2WebResourceRequestedEventArgs2_iface );
}

IMPLEMENT_UNKNOWN( resource_args, ICoreWebView2WebResourceRequestedEventArgs2,
{
    ICoreWebView2WebResourceRequest_Release( &object->request->ICoreWebView2WebResourceRequest_iface );
    if (object->response) ICoreWebView2WebResourceResponse_Release( object->response );
}, &IID_ICoreWebView2WebResourceRequestedEventArgs, &IID_ICoreWebView2WebResourceRequestedEventArgs2 )

static HRESULT STDMETHODCALLTYPE resource_args_get_Request( ICoreWebView2WebResourceRequestedEventArgs2 *iface,
        ICoreWebView2WebResourceRequest **value )
{
    struct resource_args *args = impl_from_ICoreWebView2WebResourceRequestedEventArgs2( iface );
    if (!value) return E_POINTER;
    *value = &args->request->ICoreWebView2WebResourceRequest_iface;
    ICoreWebView2WebResourceRequest_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE resource_args_get_Response( ICoreWebView2WebResourceRequestedEventArgs2 *iface,
        ICoreWebView2WebResourceResponse **value )
{
    struct resource_args *args = impl_from_ICoreWebView2WebResourceRequestedEventArgs2( iface );
    if (!value) return E_POINTER;
    /* null until the application sets one: then the request goes to the network */
    if ((*value = args->response)) ICoreWebView2WebResourceResponse_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE resource_args_put_Response( ICoreWebView2WebResourceRequestedEventArgs2 *iface,
        ICoreWebView2WebResourceResponse *value )
{
    struct resource_args *args = impl_from_ICoreWebView2WebResourceRequestedEventArgs2( iface );
    if (value) ICoreWebView2WebResourceResponse_AddRef( value );
    if (args->response) ICoreWebView2WebResourceResponse_Release( args->response );
    args->response = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE resource_args_GetDeferral( ICoreWebView2WebResourceRequestedEventArgs2 *iface,
        ICoreWebView2Deferral **deferral )
{
    struct resource_args *args = impl_from_ICoreWebView2WebResourceRequestedEventArgs2( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

static HRESULT STDMETHODCALLTYPE resource_args_get_ResourceContext( ICoreWebView2WebResourceRequestedEventArgs2 *iface,
        COREWEBVIEW2_WEB_RESOURCE_CONTEXT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WebResourceRequestedEventArgs2( iface )->context_kind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE resource_args_get_RequestedSourceKind(
        ICoreWebView2WebResourceRequestedEventArgs2 *iface,
        COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS *value )
{
    (void)iface;
    if (!value) return E_POINTER;
    *value = COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_DOCUMENT;
    return S_OK;
}

#include "resource_args_vtbl.h"

static void resource_args_complete( struct completion *completion )
{
    struct resource_args *args = CONTAINING_RECORD( completion, struct resource_args, completion );
    args->done( args->context, args->response, &args->request->ICoreWebView2WebResourceRequest_iface );
    ICoreWebView2WebResourceRequestedEventArgs2_Release( &args->ICoreWebView2WebResourceRequestedEventArgs2_iface );
}

ICoreWebView2WebResourceRequestedEventArgs *web_resource_args_create( const WCHAR *uri, const WCHAR *method,
        const WCHAR *headers, IStream *content, int resource_context,
        void (*done)( void *, ICoreWebView2WebResourceResponse *, ICoreWebView2WebResourceRequest * ),
        void *context )
{
    struct resource_args *args;
    struct request *request;

    if (!(args = calloc( 1, sizeof(*args) ))) return NULL;
    if (!(request = calloc( 1, sizeof(*request) )) || !(request->headers = calloc( 1, sizeof(*request->headers) )) ||
        !(request->uri = wcsdup( uri )) || !(request->method = wcsdup( method )))
    {
        if (request)
        {
            free( request->uri );
            free( request->headers );
            free( request );
        }
        free( args );
        return NULL;
    }
    request->headers->ICoreWebView2HttpRequestHeaders_iface.lpVtbl = &request_headers_vtbl;
    request->headers->ref = 1;
    list_init( &request->headers->headers );
    headers_parse( &request->headers->headers, headers );
    if ((request->content = content)) IStream_AddRef( content );
    request->ICoreWebView2WebResourceRequest_iface.lpVtbl = &request_vtbl;
    request->ref = 1;

    args->ICoreWebView2WebResourceRequestedEventArgs2_iface.lpVtbl = &resource_args_vtbl;
    args->ref = 2;  /* one for the completion */
    args->context_kind = (COREWEBVIEW2_WEB_RESOURCE_CONTEXT)resource_context;
    args->request = request;
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = resource_args_complete;
    return (ICoreWebView2WebResourceRequestedEventArgs *)&args->ICoreWebView2WebResourceRequestedEventArgs2_iface;
}

void web_resource_args_complete( ICoreWebView2WebResourceRequestedEventArgs *iface )
{
    completion_done( &impl_from_ICoreWebView2WebResourceRequestedEventArgs2(
            (ICoreWebView2WebResourceRequestedEventArgs2 *)iface )->completion );
}
