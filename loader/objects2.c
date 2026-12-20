/*
 * Remaining WebView2 helper objects: string collections, certificates,
 * server/client certificate event args, response received args/views, files
 * and browser extensions.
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

/* StringCollection */

struct string_collection
{
    ICoreWebView2StringCollection iface;
    LONG ref;
    WCHAR **items;
    UINT count;
};

static inline struct string_collection *impl_from_ICoreWebView2StringCollection(
        ICoreWebView2StringCollection *iface )
{
    return CONTAINING_RECORD( iface, struct string_collection, iface );
}

IMPLEMENT_UNKNOWN( string_collection, ICoreWebView2StringCollection,
{
    UINT i;
    for (i = 0; i < object->count; i++) free( object->items[i] );
    free( object->items );
}, &IID_ICoreWebView2StringCollection )

static HRESULT STDMETHODCALLTYPE string_collection_get_Count( ICoreWebView2StringCollection *iface, UINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2StringCollection( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE string_collection_GetValueAtIndex( ICoreWebView2StringCollection *iface,
        UINT index, LPWSTR *value )
{
    struct string_collection *coll = impl_from_ICoreWebView2StringCollection( iface );
    if (!value) return E_POINTER;
    *value = NULL;
    if (index >= coll->count) return E_BOUNDS;
    *value = wcsdup_co( coll->items[index] );
    return *value ? S_OK : E_OUTOFMEMORY;
}

#include "extra_string_collection_vtbl.h"

static HRESULT string_collection_create( const WCHAR **items, UINT count, ICoreWebView2StringCollection **out )
{
    struct string_collection *coll;
    UINT i;
    if (!out) return E_POINTER;
    if (!(coll = calloc( 1, sizeof(*coll) ))) return E_OUTOFMEMORY;
    coll->iface.lpVtbl = &string_collection_vtbl;
    coll->ref = 1;
    if (count && !(coll->items = calloc( count, sizeof(*coll->items) )))
    {
        free( coll );
        return E_OUTOFMEMORY;
    }
    coll->count = count;
    for (i = 0; i < count; i++)
    {
        coll->items[i] = wcsdup( items[i] );
        if (!coll->items[i]) { ICoreWebView2StringCollection_Release( &coll->iface ); return E_OUTOFMEMORY; }
    }
    *out = &coll->iface;
    return S_OK;
}

/* Certificate */

struct certificate
{
    ICoreWebView2Certificate iface;
    LONG ref;
    WCHAR *subject, *issuer, *serial, *display_name, *pem;
    double valid_from, valid_to;
    WCHAR **pem_chain;
    UINT pem_chain_count;
};

static inline struct certificate *impl_from_ICoreWebView2Certificate( ICoreWebView2Certificate *iface )
{
    return CONTAINING_RECORD( iface, struct certificate, iface );
}

IMPLEMENT_UNKNOWN( certificate, ICoreWebView2Certificate,
{
    UINT i;
    free( object->subject );
    free( object->issuer );
    free( object->serial );
    free( object->display_name );
    free( object->pem );
    for (i = 0; i < object->pem_chain_count; i++) free( object->pem_chain[i] );
    free( object->pem_chain );
}, &IID_ICoreWebView2Certificate )

static HRESULT STDMETHODCALLTYPE certificate_get_Subject( ICoreWebView2Certificate *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2Certificate( iface )->subject );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE certificate_get_Issuer( ICoreWebView2Certificate *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2Certificate( iface )->issuer );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE certificate_get_ValidFrom( ICoreWebView2Certificate *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Certificate( iface )->valid_from;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE certificate_get_ValidTo( ICoreWebView2Certificate *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2Certificate( iface )->valid_to;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE certificate_get_DerEncodedSerialNumber( ICoreWebView2Certificate *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2Certificate( iface )->serial );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE certificate_get_DisplayName( ICoreWebView2Certificate *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2Certificate( iface )->display_name );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE certificate_ToPemEncoding( ICoreWebView2Certificate *iface, LPWSTR *pem )
{
    if (!pem) return E_POINTER;
    *pem = wcsdup_co( impl_from_ICoreWebView2Certificate( iface )->pem );
    return *pem ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE certificate_get_PemEncodedIssuerCertificateChain(
        ICoreWebView2Certificate *iface, ICoreWebView2StringCollection **value )
{
    struct certificate *cert = impl_from_ICoreWebView2Certificate( iface );
    return string_collection_create( (const WCHAR **)cert->pem_chain, cert->pem_chain_count, value );
}

#include "extra_certificate_vtbl.h"

static HRESULT certificate_create_fields( const WCHAR *subject, const WCHAR *issuer, const WCHAR *serial,
        const WCHAR *display_name, const WCHAR *pem, double valid_from, double valid_to,
        const WCHAR **pem_chain, UINT pem_chain_count, ICoreWebView2Certificate **out )
{
    struct certificate *cert;
    UINT i;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!(cert = calloc( 1, sizeof(*cert) ))) return E_OUTOFMEMORY;
    cert->iface.lpVtbl = &certificate_vtbl;
    cert->ref = 1;
    cert->subject = wcsdup( subject ? subject : L"" );
    cert->issuer = wcsdup( issuer ? issuer : L"" );
    cert->serial = wcsdup( serial ? serial : L"" );
    cert->display_name = wcsdup( display_name ? display_name : L"" );
    cert->pem = wcsdup( pem ? pem : L"" );
    cert->valid_from = valid_from;
    cert->valid_to = valid_to;
    if (pem_chain_count && pem_chain)
    {
        if (!(cert->pem_chain = calloc( pem_chain_count, sizeof(*cert->pem_chain) )))
        {
            ICoreWebView2Certificate_Release( &cert->iface );
            return E_OUTOFMEMORY;
        }
        for (i = 0; i < pem_chain_count; i++)
        {
            cert->pem_chain[i] = wcsdup( pem_chain[i] ? pem_chain[i] : L"" );
            if (!cert->pem_chain[i])
            {
                cert->pem_chain_count = i;
                ICoreWebView2Certificate_Release( &cert->iface );
                return E_OUTOFMEMORY;
            }
            cert->pem_chain_count++;
        }
    }
    if (!cert->subject || !cert->issuer || !cert->serial || !cert->display_name || !cert->pem)
    {
        ICoreWebView2Certificate_Release( &cert->iface );
        return E_OUTOFMEMORY;
    }
    *out = &cert->iface;
    return S_OK;
}

static ICoreWebView2Certificate *certificate_create_default(void)
{
    ICoreWebView2Certificate *cert = NULL;
    if (FAILED(certificate_create_fields( L"", L"", L"", L"", L"", 0.0, 0.0, NULL, 0, &cert ))) return NULL;
    return cert;
}

/* Certificate metadata is sent from the host as UTF-8 strings plus double times. */
static HRESULT parse_pem_chain_blob( const BYTE **cursor, const BYTE *end, WCHAR ***pem_chain, UINT *pem_chain_count )
{
    UINT32 count, i, len;
    WCHAR **chain;
    if ((size_t)(end - *cursor) < 4) return E_INVALIDARG;
    memcpy( &count, *cursor, 4 );
    *cursor += 4;
    if (count > 1024) return E_INVALIDARG;
    chain = count ? calloc( count, sizeof(*chain) ) : NULL;
    if (count && !chain) return E_OUTOFMEMORY;
    for (i = 0; i < count; i++)
    {
        if ((size_t)(end - *cursor) < 4) { while (i) free( chain[--i] ); free( chain ); return E_INVALIDARG; }
        memcpy( &len, *cursor, 4 );
        *cursor += 4;
        if ((size_t)(end - *cursor) < len) { while (i) free( chain[--i] ); free( chain ); return E_INVALIDARG; }
        chain[i] = utf8_to_wstr( (const char *)*cursor, len );
        *cursor += len;
        if (!chain[i]) { while (i) free( chain[--i] ); free( chain ); return E_OUTOFMEMORY; }
    }
    *pem_chain = chain;
    *pem_chain_count = count;
    return S_OK;
}

static HRESULT parse_utf8_field_blob( const BYTE **cursor, const BYTE *end, WCHAR **out )
{
    UINT32 len;
    if ((size_t)(end - *cursor) < 4) return E_INVALIDARG;
    memcpy( &len, *cursor, 4 );
    *cursor += 4;
    if ((size_t)(end - *cursor) < len) return E_INVALIDARG;
    *out = utf8_to_wstr( (const char *)*cursor, len );
    *cursor += len;
    return *out ? S_OK : E_OUTOFMEMORY;
}

/* ServerCertificateErrorDetectedEventArgs */

struct server_cert_args
{
    ICoreWebView2ServerCertificateErrorDetectedEventArgs iface;
    LONG ref;
    COREWEBVIEW2_WEB_ERROR_STATUS error_status;
    WCHAR *request_uri;
    ICoreWebView2Certificate *certificate;
    COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION action;
    struct completion completion;
    void (*done)( void *, COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION );
    void *context;
};

static inline struct server_cert_args *impl_from_ICoreWebView2ServerCertificateErrorDetectedEventArgs(
        ICoreWebView2ServerCertificateErrorDetectedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct server_cert_args, iface );
}

IMPLEMENT_UNKNOWN( server_cert_args, ICoreWebView2ServerCertificateErrorDetectedEventArgs,
{
    free( object->request_uri );
    if (object->certificate) ICoreWebView2Certificate_Release( object->certificate );
}, &IID_ICoreWebView2ServerCertificateErrorDetectedEventArgs )

static HRESULT STDMETHODCALLTYPE server_cert_args_get_ErrorStatus(
        ICoreWebView2ServerCertificateErrorDetectedEventArgs *iface, COREWEBVIEW2_WEB_ERROR_STATUS *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ServerCertificateErrorDetectedEventArgs( iface )->error_status;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE server_cert_args_get_RequestUri(
        ICoreWebView2ServerCertificateErrorDetectedEventArgs *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ServerCertificateErrorDetectedEventArgs( iface )->request_uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE server_cert_args_get_ServerCertificate(
        ICoreWebView2ServerCertificateErrorDetectedEventArgs *iface, ICoreWebView2Certificate **value )
{
    struct server_cert_args *args = impl_from_ICoreWebView2ServerCertificateErrorDetectedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = args->certificate;
    if (*value) ICoreWebView2Certificate_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE server_cert_args_get_Action(
        ICoreWebView2ServerCertificateErrorDetectedEventArgs *iface,
        COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ServerCertificateErrorDetectedEventArgs( iface )->action;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE server_cert_args_put_Action(
        ICoreWebView2ServerCertificateErrorDetectedEventArgs *iface,
        COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION value )
{
    impl_from_ICoreWebView2ServerCertificateErrorDetectedEventArgs( iface )->action = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE server_cert_args_GetDeferral(
        ICoreWebView2ServerCertificateErrorDetectedEventArgs *iface, ICoreWebView2Deferral **deferral )
{
    struct server_cert_args *args = impl_from_ICoreWebView2ServerCertificateErrorDetectedEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

#include "extra_server_cert_args_vtbl.h"

static void server_cert_completion_done( struct completion *completion )
{
    struct server_cert_args *args = CONTAINING_RECORD( completion, struct server_cert_args, completion );
    args->done( args->context, args->action );
    ICoreWebView2ServerCertificateErrorDetectedEventArgs_Release( &args->iface );
}

HRESULT server_cert_args_create( const WCHAR *uri, COREWEBVIEW2_WEB_ERROR_STATUS error_status,
        const struct msg *msg, void (*done)( void *, COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION ),
        void *context, ICoreWebView2ServerCertificateErrorDetectedEventArgs **out )
{
    struct server_cert_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->iface.lpVtbl = &server_cert_args_vtbl;
    args->ref = 2;
    args->error_status = error_status;
    args->request_uri = wcsdup( uri ? uri : L"" );
    if (msg && msg->count >= 9)
    {
        WCHAR *subject = msg_wstr( msg, 2 ), *issuer = msg_wstr( msg, 3 ), *serial = msg_wstr( msg, 4 );
        WCHAR *display = msg_wstr( msg, 5 ), *pem = msg_wstr( msg, 6 );
        char *vf = msg_str( msg, 7 ), *vt = msg_str( msg, 8 );
        double valid_from = strtod( vf ? vf : "0", NULL ), valid_to = strtod( vt ? vt : "0", NULL );
        WCHAR **chain = NULL;
        UINT chain_count = 0;
        if (msg->count > 9 && msg->lengths[9] >= 4)
        {
            const BYTE *cursor = (const BYTE *)msg->fields[9], *end = cursor + msg->lengths[9];
            if (FAILED(parse_pem_chain_blob( &cursor, end, &chain, &chain_count )))
            {
                chain = NULL; chain_count = 0;
            }
        }
        certificate_create_fields( subject, issuer, serial, display, pem, valid_from, valid_to,
                                   (const WCHAR **)chain, chain_count, &args->certificate );
        while (chain_count) free( chain[--chain_count] );
        free( chain );
        free( subject ); free( issuer ); free( serial ); free( display ); free( pem );
        free( vf ); free( vt );
    }
    else args->certificate = certificate_create_default();
    args->action = COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_DEFAULT;
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = server_cert_completion_done;
    if (!args->request_uri || !args->certificate)
    {
        ICoreWebView2ServerCertificateErrorDetectedEventArgs_Release( &args->iface );
        return E_OUTOFMEMORY;
    }
    *out = &args->iface;
    return S_OK;
}

void server_cert_args_complete( ICoreWebView2ServerCertificateErrorDetectedEventArgs *iface )
{
    completion_done( &impl_from_ICoreWebView2ServerCertificateErrorDetectedEventArgs( iface )->completion );
}

/* ClientCertificate / Collection / RequestedEventArgs */

struct client_certificate
{
    ICoreWebView2ClientCertificate iface;
    LONG ref;
    WCHAR *subject, *issuer, *serial, *display_name, *pem;
    double valid_from, valid_to;
    COREWEBVIEW2_CLIENT_CERTIFICATE_KIND kind;
    WCHAR **pem_chain;
    UINT pem_chain_count;
    INT32 index;
};

static inline struct client_certificate *impl_from_ICoreWebView2ClientCertificate(
        ICoreWebView2ClientCertificate *iface )
{
    return CONTAINING_RECORD( iface, struct client_certificate, iface );
}

IMPLEMENT_UNKNOWN( client_certificate, ICoreWebView2ClientCertificate,
{
    UINT i;
    free( object->subject );
    free( object->issuer );
    free( object->serial );
    free( object->display_name );
    free( object->pem );
    for (i = 0; i < object->pem_chain_count; i++) free( object->pem_chain[i] );
    free( object->pem_chain );
}, &IID_ICoreWebView2ClientCertificate )

static HRESULT STDMETHODCALLTYPE client_certificate_get_Subject( ICoreWebView2ClientCertificate *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ClientCertificate( iface )->subject );
    return *value ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE client_certificate_get_Issuer( ICoreWebView2ClientCertificate *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ClientCertificate( iface )->issuer );
    return *value ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE client_certificate_get_ValidFrom( ICoreWebView2ClientCertificate *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ClientCertificate( iface )->valid_from;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_certificate_get_ValidTo( ICoreWebView2ClientCertificate *iface, double *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ClientCertificate( iface )->valid_to;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_certificate_get_DerEncodedSerialNumber(
        ICoreWebView2ClientCertificate *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ClientCertificate( iface )->serial );
    return *value ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE client_certificate_get_DisplayName( ICoreWebView2ClientCertificate *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ClientCertificate( iface )->display_name );
    return *value ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE client_certificate_ToPemEncoding( ICoreWebView2ClientCertificate *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ClientCertificate( iface )->pem );
    return *value ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE client_certificate_get_PemEncodedIssuerCertificateChain(
        ICoreWebView2ClientCertificate *iface, ICoreWebView2StringCollection **value )
{
    struct client_certificate *cert = impl_from_ICoreWebView2ClientCertificate( iface );
    return string_collection_create( (const WCHAR **)cert->pem_chain, cert->pem_chain_count, value );
}
static HRESULT STDMETHODCALLTYPE client_certificate_get_Kind( ICoreWebView2ClientCertificate *iface,
        COREWEBVIEW2_CLIENT_CERTIFICATE_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ClientCertificate( iface )->kind;
    return S_OK;
}

#include "extra_client_certificate_vtbl.h"

INT32 client_certificate_get_index( ICoreWebView2ClientCertificate *iface )
{
    return impl_from_ICoreWebView2ClientCertificate( iface )->index;
}

static HRESULT client_certificate_create_fields( const WCHAR *subject, const WCHAR *issuer, const WCHAR *serial,
        const WCHAR *display_name, const WCHAR *pem, double valid_from, double valid_to,
        COREWEBVIEW2_CLIENT_CERTIFICATE_KIND kind, WCHAR **pem_chain, UINT pem_chain_count, INT32 index,
        ICoreWebView2ClientCertificate **out )
{
    struct client_certificate *cert;
    if (!out) return E_POINTER;
    *out = NULL;
    if (!(cert = calloc( 1, sizeof(*cert) ))) return E_OUTOFMEMORY;
    cert->iface.lpVtbl = &client_certificate_vtbl;
    cert->ref = 1;
    cert->subject = wcsdup( subject ? subject : L"" );
    cert->issuer = wcsdup( issuer ? issuer : L"" );
    cert->serial = wcsdup( serial ? serial : L"" );
    cert->display_name = wcsdup( display_name ? display_name : L"" );
    cert->pem = wcsdup( pem ? pem : L"" );
    cert->valid_from = valid_from;
    cert->valid_to = valid_to;
    cert->kind = kind;
    cert->pem_chain = pem_chain;
    cert->pem_chain_count = pem_chain_count;
    cert->index = index;
    if (!cert->subject || !cert->issuer || !cert->serial || !cert->display_name || !cert->pem)
    {
        ICoreWebView2ClientCertificate_Release( &cert->iface );
        return E_OUTOFMEMORY;
    }
    *out = &cert->iface;
    return S_OK;
}

struct client_cert_collection
{
    ICoreWebView2ClientCertificateCollection iface;
    LONG ref;
    ICoreWebView2ClientCertificate **items;
    UINT count;
};

static inline struct client_cert_collection *impl_from_ICoreWebView2ClientCertificateCollection(
        ICoreWebView2ClientCertificateCollection *iface )
{
    return CONTAINING_RECORD( iface, struct client_cert_collection, iface );
}

IMPLEMENT_UNKNOWN( client_cert_collection, ICoreWebView2ClientCertificateCollection,
{
    UINT i;
    for (i = 0; i < object->count; i++)
        if (object->items[i]) ICoreWebView2ClientCertificate_Release( object->items[i] );
    free( object->items );
}, &IID_ICoreWebView2ClientCertificateCollection )

static HRESULT STDMETHODCALLTYPE client_cert_collection_get_Count( ICoreWebView2ClientCertificateCollection *iface,
        UINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ClientCertificateCollection( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE client_cert_collection_GetValueAtIndex(
        ICoreWebView2ClientCertificateCollection *iface, UINT index, ICoreWebView2ClientCertificate **value )
{
    struct client_cert_collection *coll = impl_from_ICoreWebView2ClientCertificateCollection( iface );
    if (!value) return E_POINTER;
    *value = NULL;
    if (index >= coll->count) return E_BOUNDS;
    *value = coll->items[index];
    ICoreWebView2ClientCertificate_AddRef( *value );
    return S_OK;
}

#include "extra_client_cert_collection_vtbl.h"

struct client_cert_args
{
    ICoreWebView2ClientCertificateRequestedEventArgs iface;
    LONG ref;
    WCHAR *host;
    int port;
    BOOL is_proxy, cancel, handled;
    ICoreWebView2StringCollection *authorities;
    struct client_cert_collection *certificates;
    ICoreWebView2ClientCertificate *selected;
    struct completion completion;
    void (*done)( void *, BOOL, BOOL, ICoreWebView2ClientCertificate * );
    void *context;
};

static inline struct client_cert_args *impl_from_ICoreWebView2ClientCertificateRequestedEventArgs(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct client_cert_args, iface );
}

IMPLEMENT_UNKNOWN( client_cert_args, ICoreWebView2ClientCertificateRequestedEventArgs,
{
    free( object->host );
    if (object->authorities) ICoreWebView2StringCollection_Release( object->authorities );
    if (object->certificates) ICoreWebView2ClientCertificateCollection_Release( &object->certificates->iface );
    if (object->selected) ICoreWebView2ClientCertificate_Release( object->selected );
}, &IID_ICoreWebView2ClientCertificateRequestedEventArgs )

static HRESULT STDMETHODCALLTYPE client_cert_args_get_Host( ICoreWebView2ClientCertificateRequestedEventArgs *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface )->host );
    return *value ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_get_Port( ICoreWebView2ClientCertificateRequestedEventArgs *iface,
        int *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface )->port;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_get_IsProxy( ICoreWebView2ClientCertificateRequestedEventArgs *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface )->is_proxy;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_get_AllowedCertificateAuthorities(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface, ICoreWebView2StringCollection **value )
{
    struct client_cert_args *args = impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = args->authorities;
    ICoreWebView2StringCollection_AddRef( *value );
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_get_MutuallyTrustedCertificates(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface, ICoreWebView2ClientCertificateCollection **value )
{
    struct client_cert_args *args = impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = &args->certificates->iface;
    ICoreWebView2ClientCertificateCollection_AddRef( *value );
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_get_SelectedCertificate(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface, ICoreWebView2ClientCertificate **value )
{
    struct client_cert_args *args = impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = args->selected;
    if (*value) ICoreWebView2ClientCertificate_AddRef( *value );
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_put_SelectedCertificate(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface, ICoreWebView2ClientCertificate *value )
{
    struct client_cert_args *args = impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface );
    if (value) ICoreWebView2ClientCertificate_AddRef( value );
    if (args->selected) ICoreWebView2ClientCertificate_Release( args->selected );
    args->selected = value;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_get_Cancel(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface )->cancel;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_put_Cancel(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface, BOOL value )
{
    impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface )->cancel = !!value;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_get_Handled(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface )->handled;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_put_Handled(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface, BOOL value )
{
    impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface )->handled = !!value;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE client_cert_args_GetDeferral(
        ICoreWebView2ClientCertificateRequestedEventArgs *iface, ICoreWebView2Deferral **deferral )
{
    struct client_cert_args *args = impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

#include "extra_client_cert_args_vtbl.h"

static void client_cert_completion_done( struct completion *completion )
{
    struct client_cert_args *args = CONTAINING_RECORD( completion, struct client_cert_args, completion );
    args->done( args->context, args->cancel, args->handled, args->selected );
    ICoreWebView2ClientCertificateRequestedEventArgs_Release( &args->iface );
}

static BOOL parse_client_cert_collection_blob( const BYTE **cursor, const BYTE *end,
                                               struct client_cert_collection *coll )
{
    UINT32 count, i;
    if ((size_t)(end - *cursor) < 4) return FALSE;
    memcpy( &count, *cursor, 4 );
    *cursor += 4;
    if (count > 1024) return FALSE;
    if (!count) return TRUE;
    if (!(coll->items = calloc( count, sizeof(*coll->items) ))) return FALSE;
    for (i = 0; i < count; i++)
    {
        WCHAR *subject = NULL, *issuer = NULL, *serial = NULL, *display = NULL, *pem = NULL;
        WCHAR **chain = NULL;
        UINT chain_count = 0;
        UINT32 kind = 0;
        double valid_from, valid_to;
        if (FAILED(parse_utf8_field_blob( cursor, end, &subject )) ||
            FAILED(parse_utf8_field_blob( cursor, end, &issuer )) ||
            FAILED(parse_utf8_field_blob( cursor, end, &serial )) ||
            FAILED(parse_utf8_field_blob( cursor, end, &display )) ||
            FAILED(parse_utf8_field_blob( cursor, end, &pem )))
            goto fail;
        if ((size_t)(end - *cursor) < 4 + 8 + 8) goto fail;
        memcpy( &kind, *cursor, 4 ); *cursor += 4;
        memcpy( &valid_from, *cursor, 8 ); *cursor += 8;
        memcpy( &valid_to, *cursor, 8 ); *cursor += 8;
        if (FAILED(parse_pem_chain_blob( cursor, end, &chain, &chain_count ))) goto fail;
        if (FAILED(client_certificate_create_fields( subject, issuer, serial, display, pem,
                valid_from, valid_to, (COREWEBVIEW2_CLIENT_CERTIFICATE_KIND)kind, chain, chain_count,
                (INT32)i, &coll->items[i] )))
        {
            goto fail;  /* the certificate finalizer owns chain after fields are assigned */
        }
        coll->count++;
        free( subject ); free( issuer ); free( serial ); free( display ); free( pem );
        continue;
fail:
        free( subject ); free( issuer ); free( serial ); free( display ); free( pem );
        goto parse_fail;
    }
    return TRUE;
parse_fail:
    return FALSE;
}

HRESULT client_cert_args_create( const struct msg *msg,
        void (*done)( void *, BOOL, BOOL, ICoreWebView2ClientCertificate * ), void *context,
        ICoreWebView2ClientCertificateRequestedEventArgs **out )
{
    struct client_cert_args *args;
    WCHAR *host = NULL;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    if (!(args->certificates = calloc( 1, sizeof(*args->certificates) )))
    {
        free( args );
        return E_OUTOFMEMORY;
    }
    args->certificates->iface.lpVtbl = &client_cert_collection_vtbl;
    args->certificates->ref = 1;
    args->iface.lpVtbl = &client_cert_args_vtbl;
    args->ref = 2;
    host = msg ? msg_wstr( msg, 0 ) : wcsdup( L"" );
    args->host = host ? host : wcsdup( L"" );   /* owned by args from here */
    args->port = msg ? (int)msg_int( msg, 1 ) : 0;
    args->is_proxy = msg ? !!msg_int( msg, 2 ) : FALSE;
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = client_cert_completion_done;
    if (FAILED(string_collection_create( NULL, 0, &args->authorities )) || !args->host)
    {
        ICoreWebView2ClientCertificateRequestedEventArgs_Release( &args->iface );
        return E_OUTOFMEMORY;
    }
    if (msg && msg->count > 3 && msg->lengths[3] >= 4)
    {
        const BYTE *cursor = (const BYTE *)msg->fields[3], *end = cursor + msg->lengths[3];
        if (!parse_client_cert_collection_blob( &cursor, end, args->certificates ))
        {
            /* keep whatever was parsed before the failure; malformed metadata must not break the request */
        }
    }
    *out = &args->iface;
    return S_OK;
}

void client_cert_args_complete( ICoreWebView2ClientCertificateRequestedEventArgs *iface )
{
    completion_done( &impl_from_ICoreWebView2ClientCertificateRequestedEventArgs( iface )->completion );
}

/* WebResourceResponseView */

struct response_view
{
    ICoreWebView2WebResourceResponseView iface;
    LONG ref;
    ICoreWebView2HttpResponseHeaders *headers;
    int status;
    WCHAR *reason;
    BYTE *body;
    UINT body_len;
};

static inline struct response_view *impl_from_ICoreWebView2WebResourceResponseView(
        ICoreWebView2WebResourceResponseView *iface )
{
    return CONTAINING_RECORD( iface, struct response_view, iface );
}

IMPLEMENT_UNKNOWN( response_view, ICoreWebView2WebResourceResponseView,
{
    if (object->headers) ICoreWebView2HttpResponseHeaders_Release( object->headers );
    free( object->reason );
    free( object->body );
}, &IID_ICoreWebView2WebResourceResponseView )

static HRESULT STDMETHODCALLTYPE response_view_get_Headers( ICoreWebView2WebResourceResponseView *iface,
        ICoreWebView2HttpResponseHeaders **value )
{
    struct response_view *view = impl_from_ICoreWebView2WebResourceResponseView( iface );
    if (!value) return E_POINTER;
    *value = view->headers;
    if (*value) ICoreWebView2HttpResponseHeaders_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE response_view_get_StatusCode( ICoreWebView2WebResourceResponseView *iface,
        int *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2WebResourceResponseView( iface )->status;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE response_view_get_ReasonPhrase( ICoreWebView2WebResourceResponseView *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2WebResourceResponseView( iface )->reason );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE response_view_GetContent( ICoreWebView2WebResourceResponseView *iface,
        ICoreWebView2WebResourceResponseViewGetContentCompletedHandler *handler )
{
    struct response_view *view = impl_from_ICoreWebView2WebResourceResponseView( iface );
    IStream *stream = NULL;
    if (!handler) return E_POINTER;
    stream_from_bytes( view->body, view->body_len, &stream );
    ICoreWebView2WebResourceResponseViewGetContentCompletedHandler_AddRef( handler );
    ICoreWebView2WebResourceResponseViewGetContentCompletedHandler_Invoke( handler, S_OK, stream );
    ICoreWebView2WebResourceResponseViewGetContentCompletedHandler_Release( handler );
    if (stream) IStream_Release( stream );
    return S_OK;
}

#include "extra_response_view_vtbl.h"

HRESULT web_resource_response_view_create( LPCWSTR headers_text, int status, const WCHAR *reason,
        const void *body, UINT body_len, ICoreWebView2WebResourceResponseView **out )
{
    struct response_view *view;
    if (!out) return E_POINTER;
    if (!(view = calloc( 1, sizeof(*view) ))) return E_OUTOFMEMORY;
    view->iface.lpVtbl = &response_view_vtbl;
    view->ref = 1;
    view->status = status;
    view->reason = wcsdup( reason ? reason : L"" );
    if (body_len && body)
    {
        view->body = malloc( body_len );
        if (!view->body) { ICoreWebView2WebResourceResponseView_Release( &view->iface ); return E_OUTOFMEMORY; }
        memcpy( view->body, body, body_len );
        view->body_len = body_len;
    }
    if (FAILED(web_response_headers_create( headers_text, &view->headers )) || !view->reason)
    {
        ICoreWebView2WebResourceResponseView_Release( &view->iface );
        return E_OUTOFMEMORY;
    }
    *out = &view->iface;
    return S_OK;
}

/* WebResourceResponseReceivedEventArgs */

struct response_received_args
{
    ICoreWebView2WebResourceResponseReceivedEventArgs iface;
    LONG ref;
    ICoreWebView2WebResourceRequest *request;
    ICoreWebView2WebResourceResponseView *response;
};

static inline struct response_received_args *impl_from_ICoreWebView2WebResourceResponseReceivedEventArgs(
        ICoreWebView2WebResourceResponseReceivedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct response_received_args, iface );
}

IMPLEMENT_UNKNOWN( response_received_args, ICoreWebView2WebResourceResponseReceivedEventArgs,
{
    if (object->request) ICoreWebView2WebResourceRequest_Release( object->request );
    if (object->response) ICoreWebView2WebResourceResponseView_Release( object->response );
}, &IID_ICoreWebView2WebResourceResponseReceivedEventArgs )

static HRESULT STDMETHODCALLTYPE response_received_args_get_Request(
        ICoreWebView2WebResourceResponseReceivedEventArgs *iface, ICoreWebView2WebResourceRequest **value )
{
    struct response_received_args *args = impl_from_ICoreWebView2WebResourceResponseReceivedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = args->request;
    if (*value) ICoreWebView2WebResourceRequest_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE response_received_args_get_Response(
        ICoreWebView2WebResourceResponseReceivedEventArgs *iface, ICoreWebView2WebResourceResponseView **value )
{
    struct response_received_args *args = impl_from_ICoreWebView2WebResourceResponseReceivedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = args->response;
    if (*value) ICoreWebView2WebResourceResponseView_AddRef( *value );
    return S_OK;
}

#include "extra_response_received_args_vtbl.h"

HRESULT web_resource_response_received_args_create( ICoreWebView2WebResourceRequest *request,
        ICoreWebView2WebResourceResponseView *response,
        ICoreWebView2WebResourceResponseReceivedEventArgs **out )
{
    struct response_received_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->iface.lpVtbl = &response_received_args_vtbl;
    args->ref = 1;
    args->request = request;
    if (request) ICoreWebView2WebResourceRequest_AddRef( request );
    args->response = response;
    if (response) ICoreWebView2WebResourceResponseView_AddRef( response );
    *out = &args->iface;
    return S_OK;
}

/* File */

struct file_obj
{
    ICoreWebView2File iface;
    LONG ref;
    WCHAR *path;
};

static inline struct file_obj *impl_from_ICoreWebView2File( ICoreWebView2File *iface )
{
    return CONTAINING_RECORD( iface, struct file_obj, iface );
}

IMPLEMENT_UNKNOWN( file_obj, ICoreWebView2File, { free( object->path ); }, &IID_ICoreWebView2File )

static HRESULT STDMETHODCALLTYPE file_obj_get_Path( ICoreWebView2File *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2File( iface )->path );
    return *value ? S_OK : E_OUTOFMEMORY;
}

#include "extra_file_obj_vtbl.h"

HRESULT file_obj_create( const WCHAR *path, ICoreWebView2File **out )
{
    struct file_obj *file;
    if (!path || !out) return E_POINTER;
    if (!(file = calloc( 1, sizeof(*file) ))) return E_OUTOFMEMORY;
    file->iface.lpVtbl = &file_obj_vtbl;
    file->ref = 1;
    file->path = wcsdup( path );
    if (!file->path) { free( file ); return E_OUTOFMEMORY; }
    *out = &file->iface;
    return S_OK;
}

/* BrowserExtension */

struct extension_obj
{
    ICoreWebView2BrowserExtension iface;
    LONG ref;
    struct host *host;
    UINT view;
    WCHAR *id, *name, *path, *marker_path;
    BOOL enabled, removed;
};

static inline struct extension_obj *impl_from_ICoreWebView2BrowserExtension( ICoreWebView2BrowserExtension *iface )
{
    return CONTAINING_RECORD( iface, struct extension_obj, iface );
}

IMPLEMENT_UNKNOWN( extension_obj, ICoreWebView2BrowserExtension,
{
    if (object->host) host_release( object->host );
    free( object->id );
    free( object->name );
    free( object->path );
    free( object->marker_path );
}, &IID_ICoreWebView2BrowserExtension )

static void extension_write_marker( struct extension_obj *ext )
{
    HANDLE file;
    char *utf8, *content;
    size_t path_len, content_len;
    DWORD written = 0;

    if (!ext->marker_path || !*ext->marker_path) return;
    if (!(utf8 = wstr_to_utf8( ext->path ? ext->path : L"" ))) return;
    path_len = strlen( utf8 );
    content = malloc( path_len + 4 );
    if (!content) { free( utf8 ); return; }
    memcpy( content, utf8, path_len );
    content[path_len] = '\n';
    content[path_len + 1] = ext->enabled ? '1' : '0';
    content[path_len + 2] = '\n';
    content_len = path_len + 3;
    free( utf8 );
    file = CreateFileW( ext->marker_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL );
    if (file != INVALID_HANDLE_VALUE)
    {
        WriteFile( file, content, (DWORD)content_len, &written, NULL );
        CloseHandle( file );
    }
    free( content );
}

static HRESULT STDMETHODCALLTYPE extension_obj_get_Id( ICoreWebView2BrowserExtension *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2BrowserExtension( iface )->id );
    return *value ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE extension_obj_get_Name( ICoreWebView2BrowserExtension *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2BrowserExtension( iface )->name );
    return *value ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE extension_obj_get_IsEnabled( ICoreWebView2BrowserExtension *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2BrowserExtension( iface )->enabled;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE extension_obj_Enable( ICoreWebView2BrowserExtension *iface, BOOL is_enabled,
        ICoreWebView2BrowserExtensionEnableCompletedHandler *handler )
{
    struct extension_obj *ext = impl_from_ICoreWebView2BrowserExtension( iface );
    ext->enabled = !!is_enabled;
    if (!ext->removed)
    {
        extension_write_marker( ext );
        if (ext->host)
        {
            struct msg_writer w;
            msg_start( &w, WV2_EXTENSION_ENABLE, ext->view, 0 );
            msg_add_wstr( &w, ext->id );
            msg_add_int( &w, ext->enabled );
            host_send( ext->host, &w );
        }
    }
    if (handler)
    {
        ICoreWebView2BrowserExtensionEnableCompletedHandler_AddRef( handler );
        ICoreWebView2BrowserExtensionEnableCompletedHandler_Invoke( handler, S_OK );
        ICoreWebView2BrowserExtensionEnableCompletedHandler_Release( handler );
    }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE extension_obj_Remove( ICoreWebView2BrowserExtension *iface,
        ICoreWebView2BrowserExtensionRemoveCompletedHandler *handler )
{
    struct extension_obj *ext = impl_from_ICoreWebView2BrowserExtension( iface );
    ext->removed = TRUE;
    ext->enabled = FALSE;
    if (ext->marker_path && *ext->marker_path) DeleteFileW( ext->marker_path );
    if (ext->host)
    {
        struct msg_writer w;
        msg_start( &w, WV2_EXTENSION_REMOVE, ext->view, 0 );
        msg_add_wstr( &w, ext->id );
        host_send( ext->host, &w );
    }
    if (handler)
    {
        ICoreWebView2BrowserExtensionRemoveCompletedHandler_AddRef( handler );
        ICoreWebView2BrowserExtensionRemoveCompletedHandler_Invoke( handler, S_OK );
        ICoreWebView2BrowserExtensionRemoveCompletedHandler_Release( handler );
    }
    return S_OK;
}

#include "extra_extension_obj_vtbl.h"

BOOL browser_extension_is_removed( ICoreWebView2BrowserExtension *iface )
{
    return impl_from_ICoreWebView2BrowserExtension( iface )->removed;
}

HRESULT browser_extension_create( struct host *host, UINT view, const WCHAR *id, const WCHAR *name, BOOL enabled,
        const WCHAR *path, const WCHAR *marker_path, ICoreWebView2BrowserExtension **out )
{
    struct extension_obj *ext;
    if (!out) return E_POINTER;
    if (!(ext = calloc( 1, sizeof(*ext) ))) return E_OUTOFMEMORY;
    ext->iface.lpVtbl = &extension_obj_vtbl;
    ext->ref = 1;
    ext->host = host;
    if (host) host_add_ref( host );
    ext->view = view;
    ext->id = wcsdup( id ? id : L"" );
    ext->name = wcsdup( name ? name : L"" );
    ext->path = wcsdup( path ? path : L"" );
    ext->marker_path = marker_path && *marker_path ? wcsdup( marker_path ) : NULL;
    ext->enabled = enabled;
    if (!ext->id || !ext->name || !ext->path) { ICoreWebView2BrowserExtension_Release( &ext->iface ); return E_OUTOFMEMORY; }
    if (ext->marker_path) extension_write_marker( ext );
    *out = &ext->iface;
    return S_OK;
}
