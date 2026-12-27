/*
 * Host objects: page script calling methods of application objects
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

#include <math.h>

#include "private.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

/* JSON to VARIANT: strings, numbers, booleans and null as themselves, arrays and
 * objects as their JSON text. */

static const char *skip_space( const char *p )
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static const char *skip_value( const char *p );

static const char *skip_string( const char *p )
{
    for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
    return *p ? p + 1 : p;
}

static const char *skip_container( const char *p, char open, char close )
{
    int depth = 0;
    for (; *p; p++)
    {
        if (*p == '"') { p = skip_string( p ) - 1; continue; }
        if (*p == open) depth++;
        else if (*p == close && !--depth) return p + 1;
    }
    return p;
}

static const char *skip_value( const char *p )
{
    p = skip_space( p );
    if (*p == '"') return skip_string( p );
    if (*p == '[') return skip_container( p, '[', ']' );
    if (*p == '{') return skip_container( p, '{', '}' );
    while (*p && *p != ',' && *p != ']' && *p != '}' && *p != ' ' && *p != '\r' && *p != '\n' && *p != '\t') p++;
    return p;
}

static BSTR parse_string( const char *p, const char *end )
{
    WCHAR *buf, *in, *out;
    BSTR ret;
    char *utf8, *q;

    /* unescape into UTF-8 first, \u escapes into UTF-16 after */
    if (!(utf8 = malloc( end - p + 1 ))) return NULL;
    for (q = utf8, p++; p < end - 1; p++)
    {
        if (*p != '\\') { *q++ = *p; continue; }
        switch (*++p)
        {
        case 'n': *q++ = '\n'; break;
        case 'r': *q++ = '\r'; break;
        case 't': *q++ = '\t'; break;
        case 'b': *q++ = '\b'; break;
        case 'f': *q++ = '\f'; break;
        case 'u':   /* keep it for the second pass */
            *q++ = 1;
            break;
        default: *q++ = *p; break;
        }
    }
    *q = 0;
    buf = utf8_to_wstr( utf8, -1 );
    free( utf8 );
    if (!buf) return NULL;

    /* second pass: the \u escapes, marked with \1 followed by four hex digits */
    for (in = out = buf; *in; )
    {
        if (*in == 1 && in[1] && in[2] && in[3] && in[4])
        {
            WCHAR hex[5] = {in[1], in[2], in[3], in[4], 0};
            *out++ = (WCHAR)wcstoul( hex, NULL, 16 );
            in += 5;
        }
        else *out++ = *in++;
    }
    *out = 0;
    ret = SysAllocString( buf );
    free( buf );
    return ret;
}

/* A page object passed to the application: an IDispatch whose properties are a copy of
 * the object's own properties, the way WebView2 passes JavaScript objects. */
struct js_object
{
    IDispatch IDispatch_iface;
    LONG ref;
    UINT count;
    BSTR *names;
    VARIANT *values;
    char *json;     /* the object as the page sent it, to give it back unchanged */
};

static const IDispatchVtbl js_object_vtbl;

static struct js_object *impl_from_js_object( IDispatch *iface )
{
    return CONTAINING_RECORD( iface, struct js_object, IDispatch_iface );
}

static struct js_object *unsafe_js_object( IUnknown *unk )
{
    IDispatch *dispatch = (IDispatch *)unk;
    return dispatch && dispatch->lpVtbl == &js_object_vtbl ? impl_from_js_object( dispatch ) : NULL;
}

static HRESULT WINAPI js_object_QueryInterface( IDispatch *iface, REFIID iid, void **out )
{
    if (IsEqualIID( iid, &IID_IUnknown ) || IsEqualIID( iid, &IID_IDispatch ))
    {
        *out = iface;
        IDispatch_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI js_object_AddRef( IDispatch *iface )
{
    return InterlockedIncrement( &impl_from_js_object( iface )->ref );
}

static ULONG WINAPI js_object_Release( IDispatch *iface )
{
    struct js_object *object = impl_from_js_object( iface );
    ULONG ref = InterlockedDecrement( &object->ref );
    UINT i;

    if (ref) return ref;
    for (i = 0; i < object->count; i++)
    {
        SysFreeString( object->names[i] );
        VariantClear( &object->values[i] );
    }
    free( object->names );
    free( object->values );
    free( object->json );
    free( object );
    return 0;
}

static HRESULT WINAPI js_object_GetTypeInfoCount( IDispatch *iface, UINT *count )
{
    *count = 0;
    return S_OK;
}

static HRESULT WINAPI js_object_GetTypeInfo( IDispatch *iface, UINT index, LCID lcid, ITypeInfo **info )
{
    *info = NULL;
    return E_NOTIMPL;
}

static HRESULT WINAPI js_object_GetIDsOfNames( IDispatch *iface, REFIID iid, LPOLESTR *names, UINT count,
                                               LCID lcid, DISPID *ids )
{
    struct js_object *object = impl_from_js_object( iface );
    HRESULT hr = S_OK;
    UINT i, j;

    for (i = 0; i < count; i++)
    {
        ids[i] = DISPID_UNKNOWN;
        if (i) { hr = DISP_E_UNKNOWNNAME; continue; }
        for (j = 0; j < object->count; j++)
            if (!wcscmp( object->names[j], names[i] )) { ids[i] = j + 1; break; }
        if (ids[i] == DISPID_UNKNOWN)
            for (j = 0; j < object->count; j++)
                if (!wcsicmp( object->names[j], names[i] )) { ids[i] = j + 1; break; }
        if (ids[i] == DISPID_UNKNOWN) hr = DISP_E_UNKNOWNNAME;
    }
    return hr;
}

static HRESULT WINAPI js_object_Invoke( IDispatch *iface, DISPID id, REFIID iid, LCID lcid, WORD flags,
                                        DISPPARAMS *params, VARIANT *result, EXCEPINFO *excep, UINT *arg_err )
{
    struct js_object *object = impl_from_js_object( iface );

    if (id < 1 || id > object->count) return DISP_E_MEMBERNOTFOUND;
    if (flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF))
    {
        if (!params || !params->cArgs) return DISP_E_BADPARAMCOUNT;
        return VariantCopyInd( &object->values[id - 1], &params->rgvarg[0] );
    }
    if (!(flags & DISPATCH_PROPERTYGET)) return DISP_E_MEMBERNOTFOUND;
    if (!result) return S_OK;
    VariantInit( result );
    return VariantCopy( result, &object->values[id - 1] );
}

static const IDispatchVtbl js_object_vtbl =
{
    js_object_QueryInterface,
    js_object_AddRef,
    js_object_Release,
    js_object_GetTypeInfoCount,
    js_object_GetTypeInfo,
    js_object_GetIDsOfNames,
    js_object_Invoke,
};

/* how deep arrays and objects from a page may nest: deeper ones are refused, not parsed on
 * the application's stack */
#define MAX_JSON_DEPTH 100

/* what parsing a call's arguments needs. functions counts the page's functions reached: the
 * parser takes them in the order of the text and stops at the first error, so they are the
 * first ones there, and the others are given back by release_page_functions. */
struct parse_ctx
{
    struct webview *webview;
    UINT32 frame_id;
    UINT functions;
};

static HRESULT parse_value( const char *p, const char *end, VARIANT *v, struct parse_ctx *ctx, UINT depth );
struct buffer;
static void put_variant( struct buffer *b, VARIANT *v, struct webview *webview );
static IDispatch *js_function_create( struct webview *webview, UINT32 frame_id, const char *id );
static const char function_marker[] = "{\"__wv2_js_function__\":\"";
#define MAX_FUNCTION_ID 40

static HRESULT parse_array( const char *p, const char *end, VARIANT *v, struct parse_ctx *ctx, UINT depth )
{
    const char *q, *e;
    SAFEARRAY *array;
    LONG count = 0, i;
    HRESULT hr = S_OK;

    for (q = skip_space( p + 1 ); q < end && *q && *q != ']'; count++)
    {
        if ((e = skip_value( q )) == q) return E_INVALIDARG;   /* a '}' or ',' where a value goes */
        q = skip_space( e );
        if (*q == ',') q = skip_space( q + 1 );
    }
    if (!(array = SafeArrayCreateVector( VT_VARIANT, 0, count ))) return E_OUTOFMEMORY;
    for (q = skip_space( p + 1 ), i = 0; i < count; i++)
    {
        VARIANT item;
        e = skip_value( q );
        if (FAILED(hr = parse_value( q, e, &item, ctx, depth + 1 ))) break;
        hr = SafeArrayPutElement( array, &i, &item );
        VariantClear( &item );
        if (FAILED(hr)) break;
        q = skip_space( e );
        if (*q == ',') q = skip_space( q + 1 );
    }
    if (FAILED(hr))
    {
        SafeArrayDestroy( array );
        return hr;
    }
    V_VT( v ) = VT_ARRAY | VT_VARIANT;
    V_ARRAY( v ) = array;
    return S_OK;
}

static HRESULT parse_object( const char *p, const char *end, VARIANT *v, struct parse_ctx *ctx, UINT depth )
{
    struct js_object *object;
    const char *q, *e;
    UINT capacity = 0;
    HRESULT hr = S_OK;

    if (!(object = calloc( 1, sizeof(*object) ))) return E_OUTOFMEMORY;
    object->IDispatch_iface.lpVtbl = &js_object_vtbl;
    object->ref = 1;
    if ((object->json = malloc( end - p + 1 )))
    {
        memcpy( object->json, p, end - p );
        object->json[end - p] = 0;
    }
    for (q = skip_space( p + 1 ); q < end && *q == '"'; )
    {
        e = skip_string( q );
        if (object->count == capacity)
        {
            UINT size = capacity ? capacity * 2 : 8;
            BSTR *names = realloc( object->names, size * sizeof(*names) );
            VARIANT *values = names ? realloc( object->values, size * sizeof(*values) ) : NULL;
            if (names) object->names = names;
            if (!values) { hr = E_OUTOFMEMORY; break; }
            object->values = values;
            capacity = size;
        }
        if (!(object->names[object->count] = parse_string( q, e ))) { hr = E_OUTOFMEMORY; break; }
        q = skip_space( e );
        if (*q != ':') { SysFreeString( object->names[object->count] ); break; }
        q = skip_space( q + 1 );
        e = skip_value( q );
        if (FAILED(hr = parse_value( q, e, &object->values[object->count], ctx, depth + 1 )))
        {
            SysFreeString( object->names[object->count] );
            break;
        }
        object->count++;
        q = skip_space( e );
        if (*q == ',') q = skip_space( q + 1 );
    }
    if (FAILED(hr))
    {
        IDispatch_Release( &object->IDispatch_iface );
        return hr;
    }
    V_VT( v ) = VT_DISPATCH;
    V_DISPATCH( v ) = &object->IDispatch_iface;
    return S_OK;
}

static HRESULT parse_value( const char *p, const char *end, VARIANT *v, struct parse_ctx *ctx, UINT depth )
{
    VariantInit( v );
    if (depth > MAX_JSON_DEPTH) return E_INVALIDARG;
    p = skip_space( p );
    if (*p == '"')
    {
        V_VT( v ) = VT_BSTR;
        return (V_BSTR( v ) = parse_string( p, end )) ? S_OK : E_OUTOFMEMORY;
    }
    if (!strncmp( p, "true", 4 ) || !strncmp( p, "false", 5 ))
    {
        V_VT( v ) = VT_BOOL;
        V_BOOL( v ) = *p == 't' ? VARIANT_TRUE : VARIANT_FALSE;
        return S_OK;
    }
    /* null and undefined arrive as VT_EMPTY, which .NET sees as null (VT_NULL would be DBNull) */
    if (!strncmp( p, "null", 4 )) return S_OK;
    if (*p == '-' || (*p >= '0' && *p <= '9'))
    {
        double d = strtod( p, NULL );
        if (d == floor( d ) && fabs( d ) < 2147483648.0)
        {
            V_VT( v ) = VT_I4;
            V_I4( v ) = (int)d;
        }
        else
        {
            V_VT( v ) = VT_R8;
            V_R8( v ) = d;
        }
        return S_OK;
    }
    if (*p == '[') return parse_array( p, end, v, ctx, depth );
    if (*p == '{')
    {
        static const char marker[] = "{\"__wv2_host_object__\":";
        const char *q;

        /* a host object proxy passed back: the application's own object */
        if (!strncmp( p, marker, sizeof(marker) - 1 ) && *(q = skip_space( p + sizeof(marker) - 1 )) == '"')
        {
            BSTR name = parse_string( q, skip_string( q ) );
            IDispatch *object = name ? webview_find_host_object( ctx->webview, name ) : NULL;

            SysFreeString( name );
            if (object)
            {
                V_VT( v ) = VT_DISPATCH;
                V_DISPATCH( v ) = object;
                return S_OK;
            }
        }
        /* a function of the page: an object the application can call */
        if (!strncmp( p, function_marker, sizeof(function_marker) - 1 ))
        {
            /* the page's id for the function: a key for its document, '-' and a number. It goes
             * into script run in that page, so nothing but those characters is taken. */
            const char *q = p + sizeof(function_marker) - 1;
            char id[MAX_FUNCTION_ID + 1];
            IDispatch *function;
            size_t len = 0;

            while (len < MAX_FUNCTION_ID && ((q[len] >= '0' && q[len] <= '9') ||
                   (q[len] >= 'a' && q[len] <= 'f') || q[len] == '-'))
                len++;
            if (!len || q[len] != '"') return E_INVALIDARG;
            memcpy( id, q, len );
            id[len] = 0;
            ctx->functions++;
            if (ctx->webview && (function = js_function_create( ctx->webview, ctx->frame_id, id )))
            {
                V_VT( v ) = VT_DISPATCH;
                V_DISPATCH( v ) = function;
            }
            return S_OK;
        }
        return parse_object( p, end, v, ctx, depth );
    }
    return S_OK;
}

/* VARIANT to JSON */

struct buffer
{
    char *data;
    size_t size, capacity;
};

static void put( struct buffer *b, const char *s, size_t len )
{
    if (b->size + len + 1 > b->capacity)
    {
        size_t capacity = max( b->capacity * 2, b->size + len + 64 );
        char *data = realloc( b->data, capacity );
        if (!data) return;
        b->data = data;
        b->capacity = capacity;
    }
    memcpy( b->data + b->size, s, len );
    b->size += len;
    b->data[b->size] = 0;
}

static void put_json_string( struct buffer *b, const WCHAR *str )
{
    char *utf8 = wstr_to_utf8( str ? str : L"" ), *p, esc[8];

    put( b, "\"", 1 );
    for (p = utf8; p && *p; p++)
    {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { esc[0] = '\\'; esc[1] = c; put( b, esc, 2 ); }
        else if (c == '\n') put( b, "\\n", 2 );
        else if (c == '\r') put( b, "\\r", 2 );
        else if (c == '\t') put( b, "\\t", 2 );
        else if (c < 0x20) { sprintf( esc, "\\u%04x", c ); put( b, esc, 6 ); }
        else put( b, (char *)&c, 1 );
    }
    put( b, "\"", 1 );
    free( utf8 );
}

static void put_variant( struct buffer *b, VARIANT *v, struct webview *webview );

/* a one-dimensional SAFEARRAY as a JSON array */
static void put_array( struct buffer *b, SAFEARRAY *array, VARTYPE vt, struct webview *webview )
{
    LONG lower, upper, i;

    if (!array || SafeArrayGetDim( array ) != 1 ||
        FAILED(SafeArrayGetLBound( array, 1, &lower )) || FAILED(SafeArrayGetUBound( array, 1, &upper )))
    {
        put( b, "null", 4 );
        return;
    }
    put( b, "[", 1 );
    for (i = lower; i <= upper; i++)
    {
        VARIANT item;

        VariantInit( &item );
        if (i > lower) put( b, ",", 1 );
        if (vt == VT_VARIANT)
        {
            if (FAILED(SafeArrayGetElement( array, &i, &item ))) VariantInit( &item );
        }
        else
        {
            V_VT( &item ) = vt;
            if (FAILED(SafeArrayGetElement( array, &i, &V_I4( &item ) ))) VariantInit( &item );
        }
        put_variant( b, &item, webview );
        VariantClear( &item );
    }
    put( b, "]", 1 );
}

static void put_variant( struct buffer *b, VARIANT *v, struct webview *webview )
{
    VARIANT str;
    char num[64];

    if (V_VT( v ) & VT_BYREF)
    {
        VARIANT copy;

        VariantInit( &copy );
        if (SUCCEEDED(VariantCopyInd( &copy, v ))) put_variant( b, &copy, webview );
        else put( b, "null", 4 );
        VariantClear( &copy );
        return;
    }
    if (V_VT( v ) & VT_ARRAY)
    {
        put_array( b, V_ARRAY( v ), V_VT( v ) & VT_TYPEMASK, webview );
        return;
    }
    switch (V_VT( v ))
    {
    case VT_EMPTY:
    case VT_NULL:
        put( b, "null", 4 );
        return;
    case VT_BOOL:
        if (V_BOOL( v )) put( b, "true", 4 );
        else put( b, "false", 5 );
        return;
    case VT_BSTR:
        put_json_string( b, V_BSTR( v ) );
        return;
    case VT_I1: case VT_I2: case VT_I4: case VT_INT: case VT_UI1: case VT_UI2: case VT_UI4: case VT_UINT:
    case VT_I8: case VT_UI8: case VT_R4: case VT_R8: case VT_DECIMAL: case VT_CY:
    {
        VARIANT d;
        VariantInit( &d );
        if (SUCCEEDED(VariantChangeType( &d, v, 0, VT_R8 )))
        {
            if (V_R8( &d ) == floor( V_R8( &d ) ) && fabs( V_R8( &d ) ) < 1e15)
                sprintf( num, "%.0f", V_R8( &d ) );
            else
                sprintf( num, "%.17g", V_R8( &d ) );
            put( b, num, strlen( num ) );
            return;
        }
        break;
    }
    case VT_DISPATCH:
    case VT_UNKNOWN:
    {
        IDispatch *dispatch = NULL;
        WCHAR *name = NULL;
        if (V_VT( v ) == VT_DISPATCH && V_DISPATCH( v ))
        {
            dispatch = V_DISPATCH( v );
            IDispatch_AddRef( dispatch );
        }
        else if (V_VT( v ) == VT_UNKNOWN && V_UNKNOWN( v ))
        {
            if (FAILED(IUnknown_QueryInterface( V_UNKNOWN( v ), &IID_IDispatch, (void **)&dispatch )))
                dispatch = NULL;
        }
        if (dispatch && unsafe_js_object( (IUnknown *)dispatch ) && unsafe_js_object( (IUnknown *)dispatch )->json)
        {
            /* a page object coming back: the page gets the object it sent */
            const char *json = unsafe_js_object( (IUnknown *)dispatch )->json;
            /* the page runs it: what a page sent may not be JSON (synchronous calls pass it
               on unchecked) */
            if (json_valid( json )) put( b, json, strlen( json ) );
            else put( b, "null", 4 );
        }
        else if (dispatch && webview &&
            SUCCEEDED(webview_register_host_object( webview, dispatch, &name )) && name)
        {
            char *utf8 = wstr_to_utf8( name );
            if (utf8)
            {
                put( b, "{\"__wv2_host_object__\":\"", 24 );
                put( b, utf8, strlen( utf8 ) );
                put( b, "\"}", 2 );
                free( utf8 );
            }
            else put( b, "null", 4 );
            free( name );
        }
        else put( b, "null", 4 );
        if (dispatch) IDispatch_Release( dispatch );
        return;
    }
    }
    VariantInit( &str );
    if (SUCCEEDED(VariantChangeType( &str, v, 0, VT_BSTR )))
    {
        put_json_string( b, V_BSTR( &str ) );
        VariantClear( &str );
    }
    else put( b, "null", 4 );
}

/* the message of a failed call, as WebView2 gives it: the exception's description, or the
 * error's system message, with the HRESULT */
static char *error_text( HRESULT hr, BSTR description )
{
    WCHAR system[256], *text = description;
    char *utf8, *ret;
    size_t len;

    static const struct { HRESULT hr; const WCHAR *text; } dispatch_errors[] =
    {
        { DISP_E_UNKNOWNNAME, L"Unknown name." },
        { DISP_E_MEMBERNOTFOUND, L"Member not found." },
        { DISP_E_BADPARAMCOUNT, L"Invalid number of parameters." },
        { DISP_E_TYPEMISMATCH, L"Type mismatch." },
        { DISP_E_PARAMNOTFOUND, L"Parameter not found." },
        { DISP_E_EXCEPTION, L"Exception occurred." },
        { DISP_E_OVERFLOW, L"Out of present range." },
        { E_NOTIMPL, L"Not implemented" },
        { E_INVALIDARG, L"The parameter is incorrect." },
    };
    unsigned int i;

    for (i = 0; (!text || !*text) && i < ARRAY_SIZE(dispatch_errors); i++)
        if (dispatch_errors[i].hr == hr) { wcscpy( system, dispatch_errors[i].text ); text = system; }
    if (!text || !*text)
    {
        DWORD n = FormatMessageW( FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, hr, 0,
                                  system, ARRAY_SIZE(system), NULL );
        while (n && (system[n - 1] == '\n' || system[n - 1] == '\r' || system[n - 1] == ' ')) system[--n] = 0;
        if (!n) wcscpy( system, L"Error" );
        text = system;
    }
    if (!(utf8 = wstr_to_utf8( text ))) return NULL;
    if (text == description) return utf8;
    len = strlen( utf8 ) + 16;
    if ((ret = malloc( len ))) snprintf( ret, len, "%s (0x%08lx)", utf8, (unsigned long)hr );
    free( utf8 );
    return ret;
}

/* A function of the page, passed to the application: as in WebView2, an object whose Invoke
 * (DISPID_VALUE) calls the function, with the arguments made JSON. The call goes to the page
 * and returns at once. It may be called, and released, on any thread: it holds only the host
 * connection, which is locked. */
struct js_function
{
    IDispatch IDispatch_iface;
    LONG ref;
    struct host *host;
    UINT view;
    UINT32 frame_id;
    char id[MAX_FUNCTION_ID + 1];
};

static inline struct js_function *impl_from_js_function( IDispatch *iface )
{
    return CONTAINING_RECORD( iface, struct js_function, IDispatch_iface );
}

/* runs window.__wv2.<call>(id[, args]) in the function's frame; nobody waits for its result */
static HRESULT js_function_send( struct js_function *function, const char *call, const char *args )
{
    struct msg_writer w;
    size_t len = strlen( call ) + (args ? strlen( args ) : 0) + MAX_FUNCTION_ID + 64;
    char *script = malloc( len );

    if (!script) return E_OUTOFMEMORY;
    snprintf( script, len, "window.__wv2 && window.__wv2.%s(\"%s\"%s%s)", call, function->id,
              args ? "," : "", args ? args : "" );
    msg_start( &w, WV2_EXECUTE_SCRIPT, function->view, 0 );
    msg_add_str( &w, script );
    msg_add_int( &w, function->frame_id );
    free( script );
    return host_send( function->host, &w );
}

static HRESULT WINAPI js_function_QueryInterface( IDispatch *iface, REFIID iid, void **out )
{
    if (IsEqualIID( iid, &IID_IUnknown ) || IsEqualIID( iid, &IID_IDispatch ))
    {
        *out = iface;
        IDispatch_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI js_function_AddRef( IDispatch *iface )
{
    return InterlockedIncrement( &impl_from_js_function( iface )->ref );
}

static ULONG WINAPI js_function_Release( IDispatch *iface )
{
    struct js_function *function = impl_from_js_function( iface );
    ULONG ref = InterlockedDecrement( &function->ref );

    if (ref) return ref;
    js_function_send( function, "releaseFunction", NULL );   /* the page may let it go */
    host_release( function->host );
    free( function );
    return 0;
}

static HRESULT WINAPI js_function_GetTypeInfoCount( IDispatch *iface, UINT *count )
{
    *count = 0;
    return S_OK;
}

static HRESULT WINAPI js_function_GetTypeInfo( IDispatch *iface, UINT index, LCID lcid, ITypeInfo **info )
{
    *info = NULL;
    return E_NOTIMPL;
}

static HRESULT WINAPI js_function_GetIDsOfNames( IDispatch *iface, REFIID iid, LPOLESTR *names, UINT count,
                                                 LCID lcid, DISPID *ids )
{
    UINT i;
    HRESULT hr = S_OK;

    /* the function itself is its default member */
    for (i = 0; i < count; i++)
    {
        if (!i && names[i] && (!names[i][0] || !wcsicmp( names[i], L"call" ))) ids[i] = DISPID_VALUE;
        else { ids[i] = DISPID_UNKNOWN; hr = DISP_E_UNKNOWNNAME; }
    }
    return hr;
}

static HRESULT WINAPI js_function_Invoke( IDispatch *iface, DISPID id, REFIID iid, LCID lcid, WORD flags,
                                          DISPPARAMS *params, VARIANT *result, EXCEPINFO *excep, UINT *arg_err )
{
    struct js_function *function = impl_from_js_function( iface );
    struct buffer b = {0};
    HRESULT hr;
    UINT i;

    if (id != DISPID_VALUE) return DISP_E_MEMBERNOTFOUND;
    if (!(flags & DISPATCH_METHOD)) return DISP_E_MEMBERNOTFOUND;
    put( &b, "[", 1 );
    /* DISPPARAMS has them last first; objects of the application are not passed on (null),
     * as this may run on any thread */
    for (i = params ? params->cArgs : 0; i > 0; i--)
    {
        if (b.size > 1) put( &b, ",", 1 );
        put_variant( &b, &params->rgvarg[i - 1], NULL );
    }
    put( &b, "]", 1 );
    if (!b.data) return E_OUTOFMEMORY;
    hr = js_function_send( function, "callFunction", b.data );
    free( b.data );
    if (result) VariantInit( result );
    return hr;
}

static const IDispatchVtbl js_function_vtbl =
{
    js_function_QueryInterface,
    js_function_AddRef,
    js_function_Release,
    js_function_GetTypeInfoCount,
    js_function_GetTypeInfo,
    js_function_GetIDsOfNames,
    js_function_Invoke,
};

static IDispatch *js_function_create( struct webview *webview, UINT32 frame_id, const char *id )
{
    struct js_function *function;

    if (!(function = calloc( 1, sizeof(*function) ))) return NULL;
    function->IDispatch_iface.lpVtbl = &js_function_vtbl;
    function->ref = 1;
    function->frame_id = frame_id;
    strcpy( function->id, id );
    webview_connection( webview, &function->host, &function->view );   /* takes a host reference */
    return &function->IDispatch_iface;
}

/* The page counts each function it sends until the object made for it is released. A call
 * that ends before its arguments are parsed (no such object or member, too many arguments)
 * makes none for some: the page is told to let those go, all of them after the first skip. */
void release_page_functions( struct webview *webview, UINT32 frame_id, const char *args_json, UINT skip )
{
    const char *p = args_json;
    UINT index = 0;

    while (webview && p && (p = strstr( p, function_marker )))
    {
        const char *q = p + sizeof(function_marker) - 1;
        char id[MAX_FUNCTION_ID + 1];
        IDispatch *function;
        size_t len = 0;

        p = q;
        while (len < MAX_FUNCTION_ID && ((q[len] >= '0' && q[len] <= '9') ||
               (q[len] >= 'a' && q[len] <= 'f') || q[len] == '-'))
            len++;
        if (!len || q[len] != '"') continue;
        if (index++ < skip) continue;
        memcpy( id, q, len );
        id[len] = 0;
        if ((function = js_function_create( webview, frame_id, id ))) IDispatch_Release( function );
    }
}

char *host_object_value( VARIANT *value, struct webview *webview )
{
    struct buffer b = {0};

    put_variant( &b, value, webview );
    return b.data ? b.data : strdup( "null" );
}

char *host_object_error( HRESULT hr, BSTR description )
{
    return error_text( hr, description );
}

/* S_FALSE: the method goes on, and the answer comes later. Never without a request (req) */
HRESULT host_object_call( IDispatch *object, const char *member, const char *args_json, struct webview *webview,
                          UINT32 frame_id, UINT req, UINT *functions, char **result_json, char **error )
{
    struct parse_ctx ctx = { webview, frame_id, 0 };
    VARIANT args[16], result;
    DISPPARAMS params = {0};
    EXCEPINFO excep = {0};
    UINT count = 0, i, arg_err;
    const char *p, *end;
    WCHAR *name;
    DISPID id, put_id = DISPID_PROPERTYPUT;
    char kind = 0;
    WORD flags;
    HRESULT hr;

    *result_json = *error = NULL;
    *functions = 0;
    /* "\1g" and "\1s" before the name: a property read or write, from awaiting or assigning
     * a member of the page's host object proxy */
    if (member && member[0] == 1 && (member[1] == 'g' || member[1] == 's'))
    {
        kind = member[1];
        member += 2;
    }
    if (!member || !(name = utf8_to_wstr( member, -1 ))) return E_INVALIDARG;
    hr = IDispatch_GetIDsOfNames( object, &IID_NULL, &name, 1, LOCALE_USER_DEFAULT, &id );
    /* reading a method of a .NET object would call it */
    if (SUCCEEDED(hr) && kind == 'g' && webview_is_method( webview, object, name ))
    {
        free( name );
        *result_json = strdup( "{\"__wv2_method__\":true}" );
        return *result_json ? S_OK : E_OUTOFMEMORY;
    }
    if (FAILED(hr))
    {
        free( name );
        *error = error_text( hr, NULL );
        return hr;
    }

    /* checked whole first, in one pass: the page may send any text (its JSON.stringify is
     * its own), and the parser below trusts its brackets */
    if (args_json && !json_valid( args_json ))
    {
        free( name );
        *error = strdup( "the arguments are not JSON" );
        return E_INVALIDARG;
    }
    /* the arguments, last first as DISPPARAMS has them */
    p = skip_space( args_json ? args_json : "[]" );
    if (*p == '[') p = skip_space( p + 1 );
    while (*p && *p != ']' && count < ARRAY_SIZE(args))
    {
        end = skip_value( p );
        if (FAILED(hr = parse_value( p, end, &args[count], &ctx, 0 ))) break;
        count++;
        p = skip_space( end );
        if (*p == ',') p = skip_space( p + 1 );
    }
    *functions = ctx.functions;
    if (SUCCEEDED(hr) && *p && *p != ']')
    {
        hr = DISP_E_BADPARAMCOUNT;   /* more arguments than we pass */
        *error = strdup( "too many arguments" );
    }
    else if (FAILED(hr)) *error = strdup( "an argument is not valid (nested too deeply?)" );
    if (FAILED(hr))
    {
        for (i = 0; i < count; i++) VariantClear( &args[i] );
        free( name );
        return hr;
    }
    for (i = 0; i < count / 2; i++)
    {
        VARIANT tmp = args[i];
        args[i] = args[count - 1 - i];
        args[count - 1 - i] = tmp;
    }
    params.rgvarg = args;
    params.cArgs = count;
    if (kind == 's')
    {
        if (count != 1)
        {
            for (i = 0; i < count; i++) VariantClear( &args[i] );
            free( name );
            *error = strdup( "a property takes one value" );
            return DISP_E_BADPARAMCOUNT;
        }
        params.rgdispidNamedArgs = &put_id;
        params.cNamedArgs = 1;
        flags = (V_VT( &args[0] ) == VT_DISPATCH || V_VT( &args[0] ) == VT_UNKNOWN) ? DISPATCH_PROPERTYPUTREF : DISPATCH_PROPERTYPUT;
    }
    else if (kind == 'g') flags = DISPATCH_PROPERTYGET;
    else flags = DISPATCH_METHOD | (count ? 0 : DISPATCH_PROPERTYGET);

    message_delivered();
    VariantInit( &result );
    hr = IDispatch_Invoke( object, id, &IID_NULL, LOCALE_USER_DEFAULT, flags, &params,
                           kind == 's' ? NULL : &result, &excep, &arg_err );
    if (hr == DISP_E_MEMBERNOTFOUND && flags == DISPATCH_PROPERTYPUTREF)
        hr = IDispatch_Invoke( object, id, &IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_PROPERTYPUT, &params,
                               NULL, &excep, &arg_err );
    for (i = 0; i < count; i++) VariantClear( &args[i] );
    if (SUCCEEDED(hr) && !kind && req && webview_await_method( webview, object, name, count, &result, req ))
    {
        free( name );
        VariantClear( &result );
        return S_FALSE;
    }
    free( name );
    /* a member that cannot be read is a method, and the page gets a function, as in Edge */
    if (kind == 'g' && (hr == DISP_E_MEMBERNOTFOUND || hr == DISP_E_BADPARAMCOUNT))
    {
        VariantClear( &result );
        SysFreeString( excep.bstrSource );
        SysFreeString( excep.bstrDescription );
        SysFreeString( excep.bstrHelpFile );
        *result_json = strdup( "{\"__wv2_method__\":true}" );
        return *result_json ? S_OK : E_OUTOFMEMORY;
    }
    if (FAILED(hr))
    {
        if (hr == DISP_E_EXCEPTION && excep.pfnDeferredFillIn) excep.pfnDeferredFillIn( &excep );
        if (hr == DISP_E_EXCEPTION && !excep.bstrDescription && FAILED(excep.scode)) hr = excep.scode;
        *error = error_text( hr, excep.bstrDescription );
        SysFreeString( excep.bstrSource );
        SysFreeString( excep.bstrDescription );
        SysFreeString( excep.bstrHelpFile );
        return hr;
    }
    *result_json = host_object_value( &result, webview );
    VariantClear( &result );
    return S_OK;
}
