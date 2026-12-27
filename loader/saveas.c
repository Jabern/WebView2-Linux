/*
 * Save As: ICoreWebView2_25 ShowSaveAsUI and SaveAsUIShowing, and the ICoreWebView2_26
 * SaveFileSecurityCheckStarting event of Save As and downloads. wv2host reads and
 * writes the page (Page.captureSnapshot, the serialized DOM, Page.getResourceContent).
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
#include "commdlg.h"
#include "shlobj.h"
#include "knownfolders.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

/* ICoreWebView2SaveAsUIShowingEventArgs */

struct save_as_args
{
    ICoreWebView2SaveAsUIShowingEventArgs iface;
    LONG ref;
    WCHAR *mime, *path;
    BOOL cancel, suppress, allow_replace;
    COREWEBVIEW2_SAVE_AS_KIND kind;
    struct completion completion;
    void (*done)( void *context, struct save_as_args *args );
    void *context;
};

static inline struct save_as_args *impl_from_ICoreWebView2SaveAsUIShowingEventArgs(
        ICoreWebView2SaveAsUIShowingEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct save_as_args, iface );
}

IMPLEMENT_UNKNOWN( save_as_args, ICoreWebView2SaveAsUIShowingEventArgs,
{
    free( object->mime );
    free( object->path );
}, &IID_ICoreWebView2SaveAsUIShowingEventArgs )

static HRESULT STDMETHODCALLTYPE save_as_args_get_ContentMimeType( ICoreWebView2SaveAsUIShowingEventArgs *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2SaveAsUIShowingEventArgs( iface )->mime );
    return *value ? S_OK : E_OUTOFMEMORY;
}

#define ARGS_BOOL( name, field ) \
static HRESULT STDMETHODCALLTYPE save_as_args_put_##name( ICoreWebView2SaveAsUIShowingEventArgs *iface, BOOL value ) \
{ \
    impl_from_ICoreWebView2SaveAsUIShowingEventArgs( iface )->field = !!value; \
    return S_OK; \
} \
static HRESULT STDMETHODCALLTYPE save_as_args_get_##name( ICoreWebView2SaveAsUIShowingEventArgs *iface, BOOL *value ) \
{ \
    if (!value) return E_POINTER; \
    *value = impl_from_ICoreWebView2SaveAsUIShowingEventArgs( iface )->field; \
    return S_OK; \
}

ARGS_BOOL( Cancel, cancel )
ARGS_BOOL( SuppressDefaultDialog, suppress )
ARGS_BOOL( AllowReplace, allow_replace )

static HRESULT STDMETHODCALLTYPE save_as_args_GetDeferral( ICoreWebView2SaveAsUIShowingEventArgs *iface,
        ICoreWebView2Deferral **value )
{
    struct save_as_args *args = impl_from_ICoreWebView2SaveAsUIShowingEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, value );
}

static HRESULT STDMETHODCALLTYPE save_as_args_put_SaveAsFilePath( ICoreWebView2SaveAsUIShowingEventArgs *iface,
        LPCWSTR value )
{
    struct save_as_args *args = impl_from_ICoreWebView2SaveAsUIShowingEventArgs( iface );
    WCHAR *copy;
    if (!value) return E_INVALIDARG;
    if (!(copy = wcsdup( value ))) return E_OUTOFMEMORY;
    free( args->path );
    args->path = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE save_as_args_get_SaveAsFilePath( ICoreWebView2SaveAsUIShowingEventArgs *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2SaveAsUIShowingEventArgs( iface )->path );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE save_as_args_put_Kind( ICoreWebView2SaveAsUIShowingEventArgs *iface,
        COREWEBVIEW2_SAVE_AS_KIND value )
{
    if ((UINT)value > COREWEBVIEW2_SAVE_AS_KIND_COMPLETE) return E_INVALIDARG;
    impl_from_ICoreWebView2SaveAsUIShowingEventArgs( iface )->kind = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE save_as_args_get_Kind( ICoreWebView2SaveAsUIShowingEventArgs *iface,
        COREWEBVIEW2_SAVE_AS_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2SaveAsUIShowingEventArgs( iface )->kind;
    return S_OK;
}

#include "save_as_args_vtbl.h"

static void save_as_args_complete( struct completion *completion )
{
    struct save_as_args *args = CONTAINING_RECORD( completion, struct save_as_args, completion );
    args->done( args->context, args );
    ICoreWebView2SaveAsUIShowingEventArgs_Release( &args->iface );
}

/* ICoreWebView2SaveFileSecurityCheckStartingEventArgs */

struct security_args
{
    ICoreWebView2SaveFileSecurityCheckStartingEventArgs iface;
    LONG ref;
    WCHAR *origin, *extension, *path;
    BOOL cancel, suppress;
    struct completion completion;
    void (*done)( void *context, BOOL cancel );
    void *context;
};

static inline struct security_args *impl_from_ICoreWebView2SaveFileSecurityCheckStartingEventArgs(
        ICoreWebView2SaveFileSecurityCheckStartingEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct security_args, iface );
}

IMPLEMENT_UNKNOWN( security_args, ICoreWebView2SaveFileSecurityCheckStartingEventArgs,
{
    free( object->origin );
    free( object->extension );
    free( object->path );
}, &IID_ICoreWebView2SaveFileSecurityCheckStartingEventArgs )

#define SECURITY_STRING( name, field ) \
static HRESULT STDMETHODCALLTYPE security_args_get_##name( ICoreWebView2SaveFileSecurityCheckStartingEventArgs *iface, \
        LPWSTR *value ) \
{ \
    if (!value) return E_POINTER; \
    *value = wcsdup_co( impl_from_ICoreWebView2SaveFileSecurityCheckStartingEventArgs( iface )->field ); \
    return *value ? S_OK : E_OUTOFMEMORY; \
}

SECURITY_STRING( DocumentOriginUri, origin )
SECURITY_STRING( FileExtension, extension )
SECURITY_STRING( FilePath, path )

#define SECURITY_BOOL( name, field ) \
static HRESULT STDMETHODCALLTYPE security_args_put_##name( ICoreWebView2SaveFileSecurityCheckStartingEventArgs *iface, \
        BOOL value ) \
{ \
    impl_from_ICoreWebView2SaveFileSecurityCheckStartingEventArgs( iface )->field = !!value; \
    return S_OK; \
} \
static HRESULT STDMETHODCALLTYPE security_args_get_##name( ICoreWebView2SaveFileSecurityCheckStartingEventArgs *iface, \
        BOOL *value ) \
{ \
    if (!value) return E_POINTER; \
    *value = impl_from_ICoreWebView2SaveFileSecurityCheckStartingEventArgs( iface )->field; \
    return S_OK; \
}

SECURITY_BOOL( CancelSave, cancel )
SECURITY_BOOL( SuppressDefaultPolicy, suppress )

static HRESULT STDMETHODCALLTYPE security_args_GetDeferral( ICoreWebView2SaveFileSecurityCheckStartingEventArgs *iface,
        ICoreWebView2Deferral **value )
{
    struct security_args *args = impl_from_ICoreWebView2SaveFileSecurityCheckStartingEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, value );
}

#include "security_args_vtbl.h"

static void security_args_complete( struct completion *completion )
{
    struct security_args *args = CONTAINING_RECORD( completion, struct security_args, completion );
    args->done( args->context, args->cancel );
    ICoreWebView2SaveFileSecurityCheckStartingEventArgs_Release( &args->iface );
}

/* "scheme://host[:port]" of a URL, or the URL itself when it has no host */
WCHAR *url_origin( const WCHAR *url )
{
    const WCHAR *p = wcsstr( url, L"://" ), *end;
    WCHAR *origin;
    if (!p) return wcsdup( url );
    end = p + 3;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    if (!(origin = malloc( (end - url + 1) * sizeof(WCHAR) ))) return NULL;
    memcpy( origin, url, (end - url) * sizeof(WCHAR) );
    origin[end - url] = 0;
    return origin;
}

/* Raises SaveFileSecurityCheckStarting for a file about to be saved from a page at url;
 * done( context, cancel ) runs once the handlers and their deferrals finished (at once
 * when there are none). */
void save_security_check( struct event_list *list, IUnknown *sender, const WCHAR *url, const WCHAR *path,
                          void (*done)( void *context, BOOL cancel ), void *context )
{
    struct security_args *args;
    const WCHAR *name, *dot;

    if (!event_has_handlers( list ) || !(args = calloc( 1, sizeof(*args) )))
    {
        done( context, FALSE );
        return;
    }
    args->iface.lpVtbl = &security_args_vtbl;
    args->ref = 2;  /* one for completion */
    name = wcsrchr( path, '\\' );
    name = name ? name + 1 : path;
    dot = wcsrchr( name, '.' );
    args->origin = url_origin( url ? url : L"" );
    args->extension = wcsdup( dot ? dot : L"" );
    args->path = wcsdup( path );
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = security_args_complete;
    if (!args->origin || !args->extension || !args->path)
    {
        ICoreWebView2SaveFileSecurityCheckStartingEventArgs_Release( &args->iface );
        ICoreWebView2SaveFileSecurityCheckStartingEventArgs_Release( &args->iface );
        done( context, FALSE );
        return;
    }
    event_invoke( list, sender, (IUnknown *)&args->iface );
    completion_done( &args->completion );
}

/* The Save As operations of a WebView */

struct save_as_op
{
    struct list entry;
    struct save_as *owner;
    UINT req;
    ICoreWebView2ShowSaveAsUICompletedHandler *handler;
    WCHAR *mime, *title, *url, *path;
    COREWEBVIEW2_SAVE_AS_KIND kind;
    BOOL is_html, writing;
    BOOL in_event;   /* an event's handlers or deferrals, or the file dialog, still hold op */
};

struct save_as
{
    struct host *host;
    UINT view;
    struct controller *controller;
    IUnknown *sender;   /* not referenced: the WebView owns this */
    struct event_list *showing, *security;
    struct list ops;
};

struct save_as *save_as_create( struct host *host, UINT view, struct controller *controller, IUnknown *sender,
                                struct event_list *showing, struct event_list *security )
{
    struct save_as *save_as = calloc( 1, sizeof(*save_as) );
    if (!save_as) return NULL;
    save_as->host = host;
    save_as->view = view;
    save_as->controller = controller;
    save_as->sender = sender;
    save_as->showing = showing;
    save_as->security = security;
    list_init( &save_as->ops );
    return save_as;
}

static void op_finish( struct save_as_op *op, HRESULT hr, COREWEBVIEW2_SAVE_AS_UI_RESULT result )
{
    TRACE( "op %p, hr %#lx, result %d\n", op, hr, result );
    list_remove( &op->entry );
    list_init( &op->entry );
    if (op->handler)
    {
        message_delivered();
        CALL_APPLICATION( ICoreWebView2ShowSaveAsUICompletedHandler_Invoke( op->handler, hr, result ) );
        ICoreWebView2ShowSaveAsUICompletedHandler_Release( op->handler );
    }
    free( op->mime );
    free( op->title );
    free( op->url );
    free( op->path );
    free( op );
}

void save_as_destroy( struct save_as *save_as )
{
    struct save_as_op *op, *next;
    if (!save_as) return;
    LIST_FOR_EACH_ENTRY_SAFE( op, next, &save_as->ops, struct save_as_op, entry )
    {
        op->owner = NULL;
        if (!op->in_event)
        {
            op_finish( op, HRESULT_FROM_WIN32( ERROR_INVALID_STATE ), COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
            continue;
        }
        /* the event's completion finishes it */
        list_remove( &op->entry );
        list_init( &op->entry );
    }
    free( save_as );
}

static struct save_as_op *op_find( struct save_as *save_as, UINT req )
{
    struct save_as_op *op;
    LIST_FOR_EACH_ENTRY( op, &save_as->ops, struct save_as_op, entry )
        if (op->req == req) return op;
    return NULL;
}

static BOOL mime_is_html( const WCHAR *mime )
{
    return !wcsicmp( mime, L"text/html" ) || !wcsicmp( mime, L"application/xhtml+xml" );
}

static const WCHAR *mime_extension( const WCHAR *mime )
{
    static const struct { const WCHAR *mime, *ext; } types[] =
    {
        { L"text/html", L".html" }, { L"application/xhtml+xml", L".xhtml" }, { L"text/plain", L".txt" },
        { L"application/pdf", L".pdf" }, { L"application/json", L".json" }, { L"text/xml", L".xml" },
        { L"application/xml", L".xml" }, { L"image/svg+xml", L".svg" }, { L"image/png", L".png" },
        { L"image/jpeg", L".jpg" }, { L"image/gif", L".gif" }, { L"image/webp", L".webp" },
        { L"image/bmp", L".bmp" }, { L"text/css", L".css" }, { L"text/javascript", L".js" },
        { L"video/mp4", L".mp4" }, { L"audio/mpeg", L".mp3" },
    };
    unsigned int i;
    for (i = 0; i < ARRAY_SIZE(types); i++) if (!wcsicmp( mime, types[i].mime )) return types[i].ext;
    return L"";
}

/* The file name Save As suggests: the page title, else the URL's last part, else "download" */
static WCHAR *default_path( struct save_as_op *op )
{
    WCHAR name[MAX_PATH] = L"", *folder = NULL, *path, *p;
    const WCHAR *ext = mime_extension( op->mime ), *src = op->title;
    size_t len;

    if (!*src || !op->is_html)
    {
        const WCHAR *end = op->url + wcscspn( op->url, L"?#" ), *start = end;
        while (start > op->url && start[-1] != '/') start--;
        if (start > op->url && end > start && wcsncmp( start - 2, L"//", 2 ) && end - start < MAX_PATH - 1)
        {
            memcpy( name, start, (end - start) * sizeof(WCHAR) );
            name[end - start] = 0;
            if (wcschr( name, '.' )) ext = L"";
        }
        if (!op->is_html || !*src) src = name;
    }
    if (src != name) lstrcpynW( name, src, 100 );
    for (p = name; *p; p++) if (*p < 32 || wcschr( L"\\/:*?\"<>|", *p )) *p = '_';
    while ((len = wcslen( name )) && (name[len - 1] == ' ' || name[len - 1] == '.')) name[len - 1] = 0;
    for (p = name; *p == ' '; p++) ;
    if (!*p) p = (WCHAR *)L"download";

    if (FAILED(SHGetKnownFolderPath( &FOLDERID_Downloads, KF_FLAG_CREATE, NULL, &folder ))) folder = NULL;
    len = (folder ? wcslen( folder ) : 0) + wcslen( p ) + wcslen( ext ) + 2;
    if ((path = malloc( len * sizeof(WCHAR) )))
        swprintf( path, len, L"%s%s%s%s", folder ? folder : L"", folder ? L"\\" : L"", p, ext );
    CoTaskMemFree( folder );
    return path;
}

/* The system Save As dialog; FALSE when the user cancelled */
static BOOL show_dialog( struct save_as_op *op )
{
    static const WCHAR html_filter[] =
        L"Webpage, Complete (*.htm;*.html)\0*.htm;*.html\0"
        L"Webpage, HTML Only (*.htm;*.html)\0*.htm;*.html\0"
        L"Webpage, Single File (*.mhtml)\0*.mhtml\0";
    static const WCHAR any_filter[] = L"All Files (*.*)\0*.*\0";
    WCHAR file[MAX_PATH * 2];
    OPENFILENAMEW ofn = { sizeof(ofn) };
    HWND window = op->owner && op->owner->controller ? controller_window( op->owner->controller ) : NULL;

    lstrcpynW( file, op->path, ARRAY_SIZE(file) );
    ofn.hwndOwner = window ? GetAncestor( window, GA_ROOT ) : NULL;
    ofn.lpstrFilter = op->is_html ? html_filter : any_filter;
    ofn.nFilterIndex = op->is_html ? (op->kind == COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY ? 2 :
                                      op->kind == COREWEBVIEW2_SAVE_AS_KIND_SINGLE_FILE ? 3 : 1) : 1;
    ofn.lpstrFile = file;
    ofn.nMaxFile = ARRAY_SIZE(file);
    ofn.lpstrDefExt = op->is_html ? L"html" : NULL;
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_EXPLORER;
    if (!GetSaveFileNameW( &ofn )) return FALSE;
    if (op->is_html)
        op->kind = ofn.nFilterIndex == 2 ? COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY :
                   ofn.nFilterIndex == 3 ? COREWEBVIEW2_SAVE_AS_KIND_SINGLE_FILE : COREWEBVIEW2_SAVE_AS_KIND_COMPLETE;
    free( op->path );
    op->path = wcsdup( file );
    return op->path != NULL;
}

static BOOL path_valid( const WCHAR *path )
{
    WCHAR parent[MAX_PATH * 2], *slash;
    DWORD attr;
    if (!((path[0] && path[1] == ':' && path[2] == '\\') || (path[0] == '\\' && path[1] == '\\'))) return FALSE;
    if (wcslen( path ) >= ARRAY_SIZE(parent)) return FALSE;
    wcscpy( parent, path );
    if (!(slash = wcsrchr( parent, '\\' )) || !slash[1]) return FALSE;
    if (slash == parent + 2) slash[1] = 0; else *slash = 0;
    attr = GetFileAttributesW( parent );
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

static void op_security_done( void *context, BOOL cancel )
{
    struct save_as_op *op = context;
    struct msg_writer w;
    char *unix_path;
    int kind;
    HRESULT hr;

    op->in_event = FALSE;
    if (!op->owner)
    {
        op_finish( op, HRESULT_FROM_WIN32( ERROR_INVALID_STATE ), COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
        return;
    }
    if (cancel)
    {
        op_finish( op, S_OK, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
        return;
    }
    if (!(unix_path = wine_get_unix_file_name( op->path )))
    {
        op_finish( op, S_OK, COREWEBVIEW2_SAVE_AS_UI_RESULT_INVALID_PATH );
        return;
    }
    if (!op->is_html) kind = 0;
    else if (op->kind == COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY) kind = 1;
    else if (op->kind == COREWEBVIEW2_SAVE_AS_KIND_SINGLE_FILE) kind = 2;
    else kind = 3;
    msg_start( &w, WV2_SAVE_AS, op->owner->view, op->req );
    msg_add_int( &w, kind );
    msg_add_str( &w, unix_path );
    HeapFree( GetProcessHeap(), 0, unix_path );
    op->writing = TRUE;
    if (FAILED(hr = host_send( op->owner->host, &w ))) op_finish( op, hr, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
}

static void op_showing_done( void *context, struct save_as_args *args )
{
    struct save_as_op *op = context;
    DWORD attr;

    op->in_event = FALSE;
    if (!op->owner)
    {
        op_finish( op, HRESULT_FROM_WIN32( ERROR_INVALID_STATE ), COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
        return;
    }
    if (args->cancel)
    {
        op_finish( op, S_OK, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
        return;
    }
    if (!args->suppress)
    {
        BOOL chosen;

        /* the dialog runs a message loop, where the WebView may close or its browser go away:
           save_as_destroy then leaves the op to us, as during the event */
        op->in_event = TRUE;
        chosen = show_dialog( op );
        op->in_event = FALSE;
        if (!op->owner)
        {
            op_finish( op, HRESULT_FROM_WIN32( ERROR_INVALID_STATE ), COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
            return;
        }
        if (!chosen)
        {
            op_finish( op, S_OK, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
            return;
        }
    }
    else
    {
        WCHAR *path = wcsdup( args->path );
        if (!path)
        {
            op_finish( op, E_OUTOFMEMORY, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
            return;
        }
        free( op->path );
        op->path = path;
        op->kind = args->kind;
        if (!op->is_html && op->kind != COREWEBVIEW2_SAVE_AS_KIND_DEFAULT)
        {
            op_finish( op, S_OK, COREWEBVIEW2_SAVE_AS_UI_RESULT_KIND_NOT_SUPPORTED );
            return;
        }
        if (!path_valid( op->path ))
        {
            op_finish( op, S_OK, COREWEBVIEW2_SAVE_AS_UI_RESULT_INVALID_PATH );
            return;
        }
        attr = GetFileAttributesW( op->path );
        if (attr != INVALID_FILE_ATTRIBUTES && ((attr & FILE_ATTRIBUTE_DIRECTORY) || !args->allow_replace))
        {
            op_finish( op, S_OK, (attr & FILE_ATTRIBUTE_DIRECTORY) ? COREWEBVIEW2_SAVE_AS_UI_RESULT_INVALID_PATH
                                                                   : COREWEBVIEW2_SAVE_AS_UI_RESULT_FILE_ALREADY_EXISTS );
            return;
        }
    }
    op->in_event = TRUE;
    save_security_check( op->owner->security, op->owner->sender, op->url, op->path, op_security_done, op );
}

HRESULT save_as_show( struct save_as *save_as, ICoreWebView2ShowSaveAsUICompletedHandler *handler )
{
    struct save_as_op *op;
    struct msg_writer w;
    HRESULT hr;

    if (!(op = calloc( 1, sizeof(*op) ))) return E_OUTOFMEMORY;
    op->owner = save_as;
    op->req = host_new_request( save_as->host );
    if ((op->handler = handler)) ICoreWebView2ShowSaveAsUICompletedHandler_AddRef( handler );
    list_add_tail( &save_as->ops, &op->entry );
    msg_start( &w, WV2_SAVE_AS_INFO, save_as->view, op->req );
    if (FAILED(hr = host_send( save_as->host, &w )))
    {
        if (op->handler) ICoreWebView2ShowSaveAsUICompletedHandler_Release( op->handler );
        op->handler = NULL;
        op_finish( op, hr, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
    }
    return hr;
}

static void info_result( struct save_as *save_as, const struct msg *msg )
{
    struct save_as_op *op = op_find( save_as, msg->req );
    struct save_as_args *args;

    if (!op) return;
    if (!msg_int( msg, 0 ))
    {
        op_finish( op, E_FAIL, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
        return;
    }
    op->mime = msg_wstr( msg, 1 );
    op->title = msg_wstr( msg, 2 );
    op->url = msg_wstr( msg, 3 );
    if (!op->mime || !op->title || !op->url)
    {
        op_finish( op, E_OUTOFMEMORY, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
        return;
    }
    op->is_html = mime_is_html( op->mime );
    op->kind = COREWEBVIEW2_SAVE_AS_KIND_DEFAULT;
    if (!(op->path = default_path( op )) || !(args = calloc( 1, sizeof(*args) )))
    {
        op_finish( op, E_OUTOFMEMORY, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
        return;
    }
    args->iface.lpVtbl = &save_as_args_vtbl;
    args->ref = 2;  /* one for completion */
    args->mime = wcsdup( op->mime );
    args->path = wcsdup( op->path );
    args->kind = COREWEBVIEW2_SAVE_AS_KIND_DEFAULT;
    args->done = op_showing_done;
    args->context = op;
    args->completion.pending = 1;
    args->completion.complete = save_as_args_complete;
    if (!args->mime || !args->path)
    {
        ICoreWebView2SaveAsUIShowingEventArgs_Release( &args->iface );
        ICoreWebView2SaveAsUIShowingEventArgs_Release( &args->iface );
        op_finish( op, E_OUTOFMEMORY, COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED );
        return;
    }
    op->in_event = TRUE;
    event_invoke( save_as->showing, save_as->sender, (IUnknown *)&args->iface );
    completion_done( &args->completion );
}

/* TRUE when msg was one of Save As */
BOOL save_as_handle_message( struct save_as *save_as, const struct msg *msg )
{
    struct save_as_op *op;
    switch (msg->type)
    {
    case WV2_SAVE_AS_INFO_RESULT:
        info_result( save_as, msg );
        return TRUE;
    case WV2_SAVE_AS_RESULT:
        if ((op = op_find( save_as, msg->req )))
            op_finish( op, msg_int( msg, 0 ) ? S_OK : E_FAIL, msg_int( msg, 0 ) ? COREWEBVIEW2_SAVE_AS_UI_RESULT_SUCCESS
                                                                            : COREWEBVIEW2_SAVE_AS_UI_RESULT_INVALID_PATH );
        return TRUE;
    }
    return FALSE;
}
