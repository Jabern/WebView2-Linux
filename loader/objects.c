/*
 * Additional event arguments and helper objects: move focus, browser process
 * exit, script dialogs, permissions, downloads, context menus, authentication
 * and certificates.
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

/* MoveFocusRequestedEventArgs */

struct move_focus_args
{
    ICoreWebView2MoveFocusRequestedEventArgs ICoreWebView2MoveFocusRequestedEventArgs_iface;
    LONG ref;
    COREWEBVIEW2_MOVE_FOCUS_REASON reason;
    BOOL handled;
};

static inline struct move_focus_args *impl_from_ICoreWebView2MoveFocusRequestedEventArgs(
        ICoreWebView2MoveFocusRequestedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct move_focus_args, ICoreWebView2MoveFocusRequestedEventArgs_iface );
}

IMPLEMENT_UNKNOWN( move_focus_args, ICoreWebView2MoveFocusRequestedEventArgs, {},
                   &IID_ICoreWebView2MoveFocusRequestedEventArgs )

static HRESULT STDMETHODCALLTYPE move_focus_args_get_Reason( ICoreWebView2MoveFocusRequestedEventArgs *iface,
        COREWEBVIEW2_MOVE_FOCUS_REASON *reason )
{
    if (!reason) return E_POINTER;
    *reason = impl_from_ICoreWebView2MoveFocusRequestedEventArgs( iface )->reason;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE move_focus_args_get_Handled( ICoreWebView2MoveFocusRequestedEventArgs *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2MoveFocusRequestedEventArgs( iface )->handled;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE move_focus_args_put_Handled( ICoreWebView2MoveFocusRequestedEventArgs *iface, BOOL value )
{
    impl_from_ICoreWebView2MoveFocusRequestedEventArgs( iface )->handled = !!value;
    return S_OK;
}

#include "extra_move_focus_vtbl.h"

HRESULT move_focus_args_create( COREWEBVIEW2_MOVE_FOCUS_REASON reason,
        ICoreWebView2MoveFocusRequestedEventArgs **out )
{
    struct move_focus_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->ICoreWebView2MoveFocusRequestedEventArgs_iface.lpVtbl = &move_focus_args_vtbl;
    args->ref = 1;
    args->reason = reason;
    *out = &args->ICoreWebView2MoveFocusRequestedEventArgs_iface;
    return S_OK;
}

BOOL move_focus_args_handled( ICoreWebView2MoveFocusRequestedEventArgs *iface )
{
    return impl_from_ICoreWebView2MoveFocusRequestedEventArgs( iface )->handled;
}

/* BrowserProcessExitedEventArgs */

struct browser_exited_args
{
    ICoreWebView2BrowserProcessExitedEventArgs iface;
    LONG ref;
    COREWEBVIEW2_BROWSER_PROCESS_EXIT_KIND kind;
    UINT32 pid;
};

static inline struct browser_exited_args *impl_from_ICoreWebView2BrowserProcessExitedEventArgs(
        ICoreWebView2BrowserProcessExitedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct browser_exited_args, iface );
}

IMPLEMENT_UNKNOWN( browser_exited_args, ICoreWebView2BrowserProcessExitedEventArgs, {},
                   &IID_ICoreWebView2BrowserProcessExitedEventArgs )

static HRESULT STDMETHODCALLTYPE browser_exited_args_get_BrowserProcessExitKind(
        ICoreWebView2BrowserProcessExitedEventArgs *iface, COREWEBVIEW2_BROWSER_PROCESS_EXIT_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2BrowserProcessExitedEventArgs( iface )->kind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE browser_exited_args_get_BrowserProcessId(
        ICoreWebView2BrowserProcessExitedEventArgs *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2BrowserProcessExitedEventArgs( iface )->pid;
    return S_OK;
}

#include "extra_browser_exited_vtbl.h"

HRESULT browser_process_exited_args_create( COREWEBVIEW2_BROWSER_PROCESS_EXIT_KIND kind, UINT32 pid,
        ICoreWebView2BrowserProcessExitedEventArgs **out )
{
    struct browser_exited_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->iface.lpVtbl = &browser_exited_args_vtbl;
    args->ref = 1;
    args->kind = kind;
    args->pid = pid;
    *out = &args->iface;
    return S_OK;
}

/* ScriptDialogOpeningEventArgs */

struct script_dialog_args
{
    ICoreWebView2ScriptDialogOpeningEventArgs iface;
    LONG ref;
    WCHAR *uri, *message, *default_text, *result_text;
    COREWEBVIEW2_SCRIPT_DIALOG_KIND kind;
    BOOL accept;
    struct completion completion;
    void (*done)( void *, BOOL, const WCHAR * );
    void *context;
};

static inline struct script_dialog_args *impl_from_ICoreWebView2ScriptDialogOpeningEventArgs(
        ICoreWebView2ScriptDialogOpeningEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct script_dialog_args, iface );
}

IMPLEMENT_UNKNOWN( script_dialog_args, ICoreWebView2ScriptDialogOpeningEventArgs,
{
    free( object->uri );
    free( object->message );
    free( object->default_text );
    free( object->result_text );
}, &IID_ICoreWebView2ScriptDialogOpeningEventArgs )

static HRESULT STDMETHODCALLTYPE script_dialog_args_get_Uri( ICoreWebView2ScriptDialogOpeningEventArgs *iface, LPWSTR *uri )
{
    if (!uri) return E_POINTER;
    *uri = wcsdup_co( impl_from_ICoreWebView2ScriptDialogOpeningEventArgs( iface )->uri );
    return *uri ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE script_dialog_args_get_Kind( ICoreWebView2ScriptDialogOpeningEventArgs *iface,
        COREWEBVIEW2_SCRIPT_DIALOG_KIND *kind )
{
    if (!kind) return E_POINTER;
    *kind = impl_from_ICoreWebView2ScriptDialogOpeningEventArgs( iface )->kind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE script_dialog_args_get_Message( ICoreWebView2ScriptDialogOpeningEventArgs *iface,
        LPWSTR *message )
{
    if (!message) return E_POINTER;
    *message = wcsdup_co( impl_from_ICoreWebView2ScriptDialogOpeningEventArgs( iface )->message );
    return *message ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE script_dialog_args_Accept( ICoreWebView2ScriptDialogOpeningEventArgs *iface )
{
    impl_from_ICoreWebView2ScriptDialogOpeningEventArgs( iface )->accept = TRUE;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE script_dialog_args_get_DefaultText( ICoreWebView2ScriptDialogOpeningEventArgs *iface,
        LPWSTR *text )
{
    if (!text) return E_POINTER;
    *text = wcsdup_co( impl_from_ICoreWebView2ScriptDialogOpeningEventArgs( iface )->default_text );
    return *text ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE script_dialog_args_get_ResultText( ICoreWebView2ScriptDialogOpeningEventArgs *iface,
        LPWSTR *text )
{
    if (!text) return E_POINTER;
    *text = wcsdup_co( impl_from_ICoreWebView2ScriptDialogOpeningEventArgs( iface )->result_text );
    return *text ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE script_dialog_args_put_ResultText( ICoreWebView2ScriptDialogOpeningEventArgs *iface,
        LPCWSTR text )
{
    struct script_dialog_args *args = impl_from_ICoreWebView2ScriptDialogOpeningEventArgs( iface );
    WCHAR *copy = wcsdup( text ? text : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( args->result_text );
    args->result_text = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE script_dialog_args_GetDeferral( ICoreWebView2ScriptDialogOpeningEventArgs *iface,
        ICoreWebView2Deferral **deferral )
{
    struct script_dialog_args *args = impl_from_ICoreWebView2ScriptDialogOpeningEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

#include "extra_script_dialog_vtbl.h"

static void script_dialog_complete( struct completion *completion )
{
    struct script_dialog_args *args = CONTAINING_RECORD( completion, struct script_dialog_args, completion );
    args->done( args->context, args->accept, args->result_text );
    ICoreWebView2ScriptDialogOpeningEventArgs_Release( &args->iface );
}

HRESULT script_dialog_args_create( const WCHAR *uri, COREWEBVIEW2_SCRIPT_DIALOG_KIND kind, const WCHAR *message,
        const WCHAR *default_text, void (*done)( void *, BOOL, const WCHAR * ), void *context,
        ICoreWebView2ScriptDialogOpeningEventArgs **out )
{
    struct script_dialog_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->iface.lpVtbl = &script_dialog_args_vtbl;
    args->ref = 2;  /* one for completion */
    args->uri = wcsdup( uri ? uri : L"" );
    args->message = wcsdup( message ? message : L"" );
    args->default_text = wcsdup( default_text ? default_text : L"" );
    args->result_text = wcsdup( default_text ? default_text : L"" );
    args->kind = kind;
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = script_dialog_complete;
    if (!args->uri || !args->message || !args->default_text || !args->result_text)
    {
        ICoreWebView2ScriptDialogOpeningEventArgs_Release( &args->iface );
        return E_OUTOFMEMORY;
    }
    *out = &args->iface;
    return S_OK;
}

void script_dialog_args_complete( ICoreWebView2ScriptDialogOpeningEventArgs *iface )
{
    struct script_dialog_args *args = impl_from_ICoreWebView2ScriptDialogOpeningEventArgs( iface );
    completion_done( &args->completion );
}

/* PermissionRequestedEventArgs */

struct permission_args
{
    ICoreWebView2PermissionRequestedEventArgs3 iface;
    LONG ref;
    WCHAR *uri;
    COREWEBVIEW2_PERMISSION_KIND kind;
    BOOL user_initiated, handled, saves;
    COREWEBVIEW2_PERMISSION_STATE state;
    struct completion completion;
    void (*done)( void *, COREWEBVIEW2_PERMISSION_STATE, BOOL, BOOL );
    void *context;
};

static inline struct permission_args *impl_from_ICoreWebView2PermissionRequestedEventArgs3(
        ICoreWebView2PermissionRequestedEventArgs3 *iface )
{
    return CONTAINING_RECORD( iface, struct permission_args, iface );
}

IMPLEMENT_UNKNOWN( permission_args, ICoreWebView2PermissionRequestedEventArgs3,
{
    free( object->uri );
}, &IID_ICoreWebView2PermissionRequestedEventArgs, &IID_ICoreWebView2PermissionRequestedEventArgs2,
   &IID_ICoreWebView2PermissionRequestedEventArgs3 )

static HRESULT STDMETHODCALLTYPE permission_args_get_Uri( ICoreWebView2PermissionRequestedEventArgs3 *iface,
        LPWSTR *uri )
{
    if (!uri) return E_POINTER;
    *uri = wcsdup_co( impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface )->uri );
    return *uri ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE permission_args_get_PermissionKind(
        ICoreWebView2PermissionRequestedEventArgs3 *iface, COREWEBVIEW2_PERMISSION_KIND *kind )
{
    if (!kind) return E_POINTER;
    *kind = impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface )->kind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permission_args_get_IsUserInitiated(
        ICoreWebView2PermissionRequestedEventArgs3 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface )->user_initiated;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permission_args_get_State( ICoreWebView2PermissionRequestedEventArgs3 *iface,
        COREWEBVIEW2_PERMISSION_STATE *state )
{
    if (!state) return E_POINTER;
    *state = impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface )->state;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permission_args_put_State( ICoreWebView2PermissionRequestedEventArgs3 *iface,
        COREWEBVIEW2_PERMISSION_STATE state )
{
    impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface )->state = state;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permission_args_GetDeferral( ICoreWebView2PermissionRequestedEventArgs3 *iface,
        ICoreWebView2Deferral **deferral )
{
    struct permission_args *args = impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

static HRESULT STDMETHODCALLTYPE permission_args_get_Handled( ICoreWebView2PermissionRequestedEventArgs3 *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface )->handled;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permission_args_put_Handled( ICoreWebView2PermissionRequestedEventArgs3 *iface,
        BOOL value )
{
    impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface )->handled = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permission_args_get_SavesInProfile(
        ICoreWebView2PermissionRequestedEventArgs3 *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface )->saves;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE permission_args_put_SavesInProfile(
        ICoreWebView2PermissionRequestedEventArgs3 *iface, BOOL value )
{
    impl_from_ICoreWebView2PermissionRequestedEventArgs3( iface )->saves = !!value;
    return S_OK;
}

#include "extra_permission_args_vtbl.h"

static void permission_args_completion_done( struct completion *completion )
{
    struct permission_args *args = CONTAINING_RECORD( completion, struct permission_args, completion );
    args->done( args->context, args->state, args->handled, args->saves );
    ICoreWebView2PermissionRequestedEventArgs3_Release( &args->iface );
}

HRESULT permission_args_create( const WCHAR *uri, COREWEBVIEW2_PERMISSION_KIND kind, BOOL user_initiated,
        void (*done)( void *, COREWEBVIEW2_PERMISSION_STATE, BOOL, BOOL ), void *context,
        ICoreWebView2PermissionRequestedEventArgs **out )
{
    struct permission_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->iface.lpVtbl = &permission_args_vtbl;
    args->ref = 2;
    args->uri = wcsdup( uri ? uri : L"" );
    args->kind = kind;
    args->user_initiated = user_initiated;
    args->state = COREWEBVIEW2_PERMISSION_STATE_DEFAULT;
    args->saves = TRUE;
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = permission_args_completion_done;
    if (!args->uri) { free( args ); return E_OUTOFMEMORY; }
    *out = (ICoreWebView2PermissionRequestedEventArgs *)&args->iface;
    return S_OK;
}

void permission_args_complete( ICoreWebView2PermissionRequestedEventArgs *iface )
{
    struct permission_args *args = impl_from_ICoreWebView2PermissionRequestedEventArgs3(
            (ICoreWebView2PermissionRequestedEventArgs3 *)iface );
    completion_done( &args->completion );
}

/* DownloadOperation and DownloadStartingEventArgs */

struct download_operation
{
    ICoreWebView2DownloadOperation iface;
    LONG ref;
    INT64 id;
    struct host *host;
    UINT view;
    struct list *owner_list;
    struct list entry;
    BOOL registered;
    WCHAR *uri, *content_disposition, *mime_type, *estimated_end_time, *result_path;
    INT64 total_bytes, received_bytes;
    COREWEBVIEW2_DOWNLOAD_STATE state;
    COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON interrupt_reason;
    BOOL can_resume;
    struct event_list bytes_received_changed;
    struct event_list estimated_end_time_changed;
    struct event_list state_changed;
};

static inline struct download_operation *impl_from_ICoreWebView2DownloadOperation(
        ICoreWebView2DownloadOperation *iface )
{
    return CONTAINING_RECORD( iface, struct download_operation, iface );
}

IMPLEMENT_UNKNOWN( download_operation, ICoreWebView2DownloadOperation,
{
    if (object->registered && object->owner_list)
    {
        list_remove( &object->entry );
        object->registered = FALSE;
    }
    if (object->host) host_release( object->host );
    free( object->uri );
    free( object->content_disposition );
    free( object->mime_type );
    free( object->estimated_end_time );
    free( object->result_path );
    event_list_clear( &object->bytes_received_changed );
    event_list_clear( &object->estimated_end_time_changed );
    event_list_clear( &object->state_changed );
}, &IID_ICoreWebView2DownloadOperation )

static HRESULT STDMETHODCALLTYPE download_operation_add_BytesReceivedChanged(
        ICoreWebView2DownloadOperation *iface, ICoreWebView2BytesReceivedChangedEventHandler *handler,
        EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2DownloadOperation( iface )->bytes_received_changed,
                      (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE download_operation_remove_BytesReceivedChanged(
        ICoreWebView2DownloadOperation *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2DownloadOperation( iface )->bytes_received_changed, token );
}

static HRESULT STDMETHODCALLTYPE download_operation_add_EstimatedEndTimeChanged(
        ICoreWebView2DownloadOperation *iface, ICoreWebView2EstimatedEndTimeChangedEventHandler *handler,
        EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2DownloadOperation( iface )->estimated_end_time_changed,
                      (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE download_operation_remove_EstimatedEndTimeChanged(
        ICoreWebView2DownloadOperation *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2DownloadOperation( iface )->estimated_end_time_changed, token );
}

static HRESULT STDMETHODCALLTYPE download_operation_add_StateChanged(
        ICoreWebView2DownloadOperation *iface, ICoreWebView2StateChangedEventHandler *handler,
        EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2DownloadOperation( iface )->state_changed,
                      (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE download_operation_remove_StateChanged(
        ICoreWebView2DownloadOperation *iface, EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2DownloadOperation( iface )->state_changed, token );
}

static HRESULT STDMETHODCALLTYPE download_operation_get_Uri( ICoreWebView2DownloadOperation *iface, LPWSTR *uri )
{
    if (!uri) return E_POINTER;
    *uri = wcsdup_co( impl_from_ICoreWebView2DownloadOperation( iface )->uri );
    return *uri ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE download_operation_get_ContentDisposition(
        ICoreWebView2DownloadOperation *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2DownloadOperation( iface )->content_disposition );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE download_operation_get_MimeType( ICoreWebView2DownloadOperation *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2DownloadOperation( iface )->mime_type );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE download_operation_get_TotalBytesToReceive(
        ICoreWebView2DownloadOperation *iface, INT64 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2DownloadOperation( iface )->total_bytes;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE download_operation_get_BytesReceived( ICoreWebView2DownloadOperation *iface,
        INT64 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2DownloadOperation( iface )->received_bytes;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE download_operation_get_EstimatedEndTime( ICoreWebView2DownloadOperation *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2DownloadOperation( iface )->estimated_end_time );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE download_operation_get_ResultFilePath( ICoreWebView2DownloadOperation *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2DownloadOperation( iface )->result_path );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE download_operation_get_State( ICoreWebView2DownloadOperation *iface,
        COREWEBVIEW2_DOWNLOAD_STATE *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2DownloadOperation( iface )->state;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE download_operation_get_InterruptReason( ICoreWebView2DownloadOperation *iface,
        COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2DownloadOperation( iface )->interrupt_reason;
    return S_OK;
}

static HRESULT download_operation_send_action( struct download_operation *op, int action )
{
    struct msg_writer w;
    if (op->state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    if (!op->host) return HRESULT_FROM_WIN32( ERROR_INVALID_STATE );
    msg_start( &w, WV2_DOWNLOAD_ACTION, op->view, 0 );
    msg_add_int( &w, op->id );
    msg_add_int( &w, action );
    return host_send( op->host, &w );
}

static HRESULT STDMETHODCALLTYPE download_operation_Cancel( ICoreWebView2DownloadOperation *iface )
{
    return download_operation_send_action( impl_from_ICoreWebView2DownloadOperation( iface ), 0 );
}

static HRESULT STDMETHODCALLTYPE download_operation_Pause( ICoreWebView2DownloadOperation *iface )
{
    return download_operation_send_action( impl_from_ICoreWebView2DownloadOperation( iface ), 1 );
}

static HRESULT STDMETHODCALLTYPE download_operation_Resume( ICoreWebView2DownloadOperation *iface )
{
    return download_operation_send_action( impl_from_ICoreWebView2DownloadOperation( iface ), 2 );
}

static HRESULT STDMETHODCALLTYPE download_operation_get_CanResume( ICoreWebView2DownloadOperation *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2DownloadOperation( iface )->can_resume;
    return S_OK;
}

#include "extra_download_operation_vtbl.h"

struct download_starting_args
{
    ICoreWebView2DownloadStartingEventArgs iface;
    LONG ref;
    struct download_operation *operation;
    BOOL cancel, handled;
    WCHAR *result_path;
    struct completion completion;
    void (*done)( void *, BOOL, BOOL, const WCHAR * );
    void *context;
};

static inline struct download_starting_args *impl_from_ICoreWebView2DownloadStartingEventArgs(
        ICoreWebView2DownloadStartingEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct download_starting_args, iface );
}

IMPLEMENT_UNKNOWN( download_starting_args, ICoreWebView2DownloadStartingEventArgs,
{
    if (object->operation) ICoreWebView2DownloadOperation_Release( &object->operation->iface );
    free( object->result_path );
}, &IID_ICoreWebView2DownloadStartingEventArgs )

static HRESULT STDMETHODCALLTYPE download_starting_args_get_DownloadOperation(
        ICoreWebView2DownloadStartingEventArgs *iface, ICoreWebView2DownloadOperation **operation )
{
    struct download_starting_args *args = impl_from_ICoreWebView2DownloadStartingEventArgs( iface );
    if (!operation) return E_POINTER;
    *operation = &args->operation->iface;
    ICoreWebView2DownloadOperation_AddRef( *operation );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE download_starting_args_get_Cancel( ICoreWebView2DownloadStartingEventArgs *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2DownloadStartingEventArgs( iface )->cancel;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE download_starting_args_put_Cancel( ICoreWebView2DownloadStartingEventArgs *iface, BOOL value )
{
    impl_from_ICoreWebView2DownloadStartingEventArgs( iface )->cancel = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE download_starting_args_get_ResultFilePath( ICoreWebView2DownloadStartingEventArgs *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2DownloadStartingEventArgs( iface )->result_path );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE download_starting_args_put_ResultFilePath( ICoreWebView2DownloadStartingEventArgs *iface,
        LPCWSTR value )
{
    struct download_starting_args *args = impl_from_ICoreWebView2DownloadStartingEventArgs( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( args->result_path );
    args->result_path = copy;
    if (args->operation)
    {
        free( args->operation->result_path );
        args->operation->result_path = wcsdup( copy );
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE download_starting_args_get_Handled( ICoreWebView2DownloadStartingEventArgs *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2DownloadStartingEventArgs( iface )->handled;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE download_starting_args_put_Handled( ICoreWebView2DownloadStartingEventArgs *iface, BOOL value )
{
    impl_from_ICoreWebView2DownloadStartingEventArgs( iface )->handled = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE download_starting_args_GetDeferral( ICoreWebView2DownloadStartingEventArgs *iface,
        ICoreWebView2Deferral **deferral )
{
    struct download_starting_args *args = impl_from_ICoreWebView2DownloadStartingEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

#include "extra_download_starting_vtbl.h"

static void download_starting_completion_done( struct completion *completion )
{
    struct download_starting_args *args = CONTAINING_RECORD( completion, struct download_starting_args, completion );
    args->done( args->context, args->cancel, args->handled, args->result_path );
    ICoreWebView2DownloadStartingEventArgs_Release( &args->iface );
}

/* Whether another download that goes on writes to the file, which may not be there yet */
BOOL download_path_taken( struct list *downloads, INT64 id, const WCHAR *path )
{
    struct download_operation *op;
    LIST_FOR_EACH_ENTRY( op, downloads, struct download_operation, entry )
        if (op->id != id && (op->state == COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS ||
             op->interrupt_reason == COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_USER_PAUSED) && op->result_path && !wcsicmp( op->result_path, path ))
            return TRUE;
    return FALSE;
}

HRESULT download_starting_args_create( struct host *host, UINT view, struct list *downloads, INT64 id,
        const WCHAR *uri, const WCHAR *suggested_name, const WCHAR *full_path, INT64 total_bytes,
        const WCHAR *mime_type, const WCHAR *content_disposition,
        void (*done)( void *, BOOL, BOOL, const WCHAR * ), void *context,
        ICoreWebView2DownloadStartingEventArgs **out )
{
    struct download_starting_args *args;
    struct download_operation *op;
    WCHAR *result_path;

    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    if (!(op = calloc( 1, sizeof(*op) )))
    {
        free( args );
        return E_OUTOFMEMORY;
    }
    op->iface.lpVtbl = &download_operation_vtbl;
    op->ref = 1;
    op->id = id;
    op->host = host;
    if (host) host_add_ref( host );
    op->view = view;
    op->uri = wcsdup( uri ? uri : L"" );
    op->content_disposition = wcsdup( content_disposition ? content_disposition : L"" );
    op->mime_type = wcsdup( mime_type ? mime_type : L"" );
    op->estimated_end_time = wcsdup( L"" );
    result_path = full_path && *full_path ? wcsdup( full_path ) : wcsdup( suggested_name ? suggested_name : L"download" );
    op->result_path = result_path;
    op->total_bytes = total_bytes;
    op->state = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
    op->interrupt_reason = COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_NONE;
    op->can_resume = FALSE;
    event_list_init( &op->bytes_received_changed );
    event_list_init( &op->estimated_end_time_changed );
    event_list_init( &op->state_changed );
    if (!op->uri || !op->content_disposition || !op->mime_type || !op->estimated_end_time || !op->result_path)
    {
        ICoreWebView2DownloadOperation_Release( &op->iface );
        free( args );
        return E_OUTOFMEMORY;
    }
    if (downloads)
    {
        struct download_operation *old, *next;
        /* a download that is resumed has a new operation, and the old one hears no more of it */
        LIST_FOR_EACH_ENTRY_SAFE( old, next, downloads, struct download_operation, entry )
        {
            if (old->id != id) continue;
            op->interrupt_reason = old->interrupt_reason;
            op->received_bytes = old->received_bytes;
            list_remove( &old->entry );
            old->registered = FALSE;
            old->owner_list = NULL;
        }
        op->owner_list = downloads;
        list_add_tail( downloads, &op->entry );
        op->registered = TRUE;
    }

    args->iface.lpVtbl = &download_starting_args_vtbl;
    args->ref = 0;
    args->operation = op;
    args->result_path = wcsdup( op->result_path );
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = download_starting_completion_done;
    args->ref = 2;
    if (!args->result_path)
    {
        if (op->registered) list_remove( &op->entry );
        ICoreWebView2DownloadOperation_Release( &op->iface );
        free( args );
        return E_OUTOFMEMORY;
    }
    *out = &args->iface;
    return S_OK;
}

void download_starting_args_complete( ICoreWebView2DownloadStartingEventArgs *iface )
{
    struct download_starting_args *args = impl_from_ICoreWebView2DownloadStartingEventArgs( iface );
    completion_done( &args->completion );
}

/* The WebView's list only points at its operations (each leaves it when it goes): forget
 * them, without a reference to release */
void download_operations_clear( struct list *downloads )
{
    struct download_operation *op, *next;

    LIST_FOR_EACH_ENTRY_SAFE( op, next, downloads, struct download_operation, entry )
    {
        list_remove( &op->entry );
        op->registered = FALSE;
        op->owner_list = NULL;
    }
}

void download_operation_update( struct list *downloads, INT64 id, COREWEBVIEW2_DOWNLOAD_STATE state,
        INT64 received, INT64 total, COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON interrupt,
        const WCHAR *path, BOOL can_resume )
{
    struct download_operation *op;

    LIST_FOR_EACH_ENTRY( op, downloads, struct download_operation, entry )
    {
        BOOL bytes_changed, state_changed, ended;
        if (op->id != id) continue;
        ended = op->state != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
        bytes_changed = op->received_bytes != received || op->total_bytes != total;
        state_changed = op->state != state || op->interrupt_reason != interrupt;
        op->received_bytes = received;
        if (total >= 0) op->total_bytes = total;
        op->state = state;
        op->interrupt_reason = interrupt;
        op->can_resume = can_resume;
        if (path && *path && !ended)   /* reported again later, the path is no longer known by its Windows name */
        {
            free( op->result_path );
            op->result_path = wcsdup( path );
        }
        /* a handler may release the application's last reference */
        ICoreWebView2DownloadOperation_AddRef( &op->iface );
        if (bytes_changed) event_invoke( &op->bytes_received_changed, (IUnknown *)&op->iface, NULL );
        if (state_changed) event_invoke( &op->state_changed, (IUnknown *)&op->iface, NULL );
        ICoreWebView2DownloadOperation_Release( &op->iface );
        break;
    }
}

/* ContextMenuItem, collection, target and requested args */

struct context_menu_item;
struct context_menu_collection
{
    ICoreWebView2ContextMenuItemCollection iface;
    LONG ref;
    struct context_menu_item **items;
    UINT count, capacity;
};

struct context_menu_item
{
    ICoreWebView2ContextMenuItem iface;
    LONG ref;
    WCHAR *name, *label, *shortcut;
    INT32 command_id;
    IStream *icon;
    COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND kind;
    BOOL enabled, checked;
    struct context_menu_collection *children;
    struct event_list custom_selected;
};

static inline struct context_menu_collection *impl_from_ICoreWebView2ContextMenuItemCollection(
        ICoreWebView2ContextMenuItemCollection *iface )
{
    return CONTAINING_RECORD( iface, struct context_menu_collection, iface );
}

static inline struct context_menu_item *impl_from_ICoreWebView2ContextMenuItem(
        ICoreWebView2ContextMenuItem *iface )
{
    return CONTAINING_RECORD( iface, struct context_menu_item, iface );
}

IMPLEMENT_UNKNOWN( context_menu_collection, ICoreWebView2ContextMenuItemCollection,
{
    UINT i;
    for (i = 0; i < object->count; i++)
        if (object->items[i]) ICoreWebView2ContextMenuItem_Release( &object->items[i]->iface );
    free( object->items );
}, &IID_ICoreWebView2ContextMenuItemCollection )

static HRESULT STDMETHODCALLTYPE context_menu_collection_get_Count(
        ICoreWebView2ContextMenuItemCollection *iface, UINT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuItemCollection( iface )->count;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_collection_GetValueAtIndex(
        ICoreWebView2ContextMenuItemCollection *iface, UINT32 index, ICoreWebView2ContextMenuItem **value )
{
    struct context_menu_collection *coll = impl_from_ICoreWebView2ContextMenuItemCollection( iface );
    if (!value) return E_POINTER;
    *value = NULL;
    if (index >= coll->count) return E_BOUNDS;
    *value = &coll->items[index]->iface;
    ICoreWebView2ContextMenuItem_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_collection_RemoveValueAtIndex(
        ICoreWebView2ContextMenuItemCollection *iface, UINT32 index )
{
    struct context_menu_collection *coll = impl_from_ICoreWebView2ContextMenuItemCollection( iface );
    if (index >= coll->count) return E_BOUNDS;
    ICoreWebView2ContextMenuItem_Release( &coll->items[index]->iface );
    if (index + 1 < coll->count)
        memmove( &coll->items[index], &coll->items[index + 1],
                 (coll->count - index - 1) * sizeof(*coll->items) );
    coll->count--;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_collection_InsertValueAtIndex(
        ICoreWebView2ContextMenuItemCollection *iface, UINT32 index, ICoreWebView2ContextMenuItem *value )
{
    struct context_menu_collection *coll = impl_from_ICoreWebView2ContextMenuItemCollection( iface );
    struct context_menu_item *item;
    if (!value) return E_INVALIDARG;
    if (index > coll->count) return E_BOUNDS;
    if (coll->count == coll->capacity)
    {
        UINT capacity = coll->capacity ? coll->capacity * 2 : 4;
        struct context_menu_item **grown = realloc( coll->items, capacity * sizeof(*grown) );
        if (!grown) return E_OUTOFMEMORY;
        coll->items = grown;
        coll->capacity = capacity;
    }
    item = impl_from_ICoreWebView2ContextMenuItem( value );
    if (index < coll->count)
        memmove( &coll->items[index + 1], &coll->items[index],
                 (coll->count - index) * sizeof(*coll->items) );
    coll->items[index] = item;
    ICoreWebView2ContextMenuItem_AddRef( value );
    coll->count++;
    return S_OK;
}

#include "extra_context_menu_collection_vtbl.h"

static struct context_menu_collection *context_menu_collection_create(void)
{
    struct context_menu_collection *coll;
    if (!(coll = calloc( 1, sizeof(*coll) ))) return NULL;
    coll->iface.lpVtbl = &context_menu_collection_vtbl;
    coll->ref = 1;
    return coll;
}

IMPLEMENT_UNKNOWN( context_menu_item, ICoreWebView2ContextMenuItem,
{
    free( object->name );
    free( object->label );
    free( object->shortcut );
    if (object->icon) IStream_Release( object->icon );
    if (object->children) ICoreWebView2ContextMenuItemCollection_Release( &object->children->iface );
    event_list_clear( &object->custom_selected );
}, &IID_ICoreWebView2ContextMenuItem )

static HRESULT STDMETHODCALLTYPE context_menu_item_get_Name( ICoreWebView2ContextMenuItem *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ContextMenuItem( iface )->name );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_get_Label( ICoreWebView2ContextMenuItem *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ContextMenuItem( iface )->label );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_get_CommandId( ICoreWebView2ContextMenuItem *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuItem( iface )->command_id;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_get_ShortcutKeyDescription( ICoreWebView2ContextMenuItem *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ContextMenuItem( iface )->shortcut );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_get_Icon( ICoreWebView2ContextMenuItem *iface, IStream **value )
{
    struct context_menu_item *item = impl_from_ICoreWebView2ContextMenuItem( iface );
    if (!value) return E_POINTER;
    *value = item->icon;
    if (*value) IStream_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_get_Kind( ICoreWebView2ContextMenuItem *iface,
        COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuItem( iface )->kind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_get_IsEnabled( ICoreWebView2ContextMenuItem *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuItem( iface )->enabled;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_put_IsEnabled( ICoreWebView2ContextMenuItem *iface, BOOL value )
{
    impl_from_ICoreWebView2ContextMenuItem( iface )->enabled = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_get_IsChecked( ICoreWebView2ContextMenuItem *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuItem( iface )->checked;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_put_IsChecked( ICoreWebView2ContextMenuItem *iface, BOOL value )
{
    impl_from_ICoreWebView2ContextMenuItem( iface )->checked = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_get_Children( ICoreWebView2ContextMenuItem *iface,
        ICoreWebView2ContextMenuItemCollection **value )
{
    struct context_menu_item *item = impl_from_ICoreWebView2ContextMenuItem( iface );
    if (!value) return E_POINTER;
    if (!item->children && !(item->children = context_menu_collection_create())) return E_OUTOFMEMORY;
    *value = &item->children->iface;
    ICoreWebView2ContextMenuItemCollection_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_item_add_CustomItemSelected( ICoreWebView2ContextMenuItem *iface,
        ICoreWebView2CustomItemSelectedEventHandler *handler, EventRegistrationToken *token )
{
    return event_add( &impl_from_ICoreWebView2ContextMenuItem( iface )->custom_selected, (IUnknown *)handler, token );
}

static HRESULT STDMETHODCALLTYPE context_menu_item_remove_CustomItemSelected( ICoreWebView2ContextMenuItem *iface,
        EventRegistrationToken token )
{
    return event_remove( &impl_from_ICoreWebView2ContextMenuItem( iface )->custom_selected, token );
}

#include "extra_context_menu_item_vtbl.h"

HRESULT context_menu_item_create( const WCHAR *label, IStream *icon, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND kind,
        INT32 command_id, ICoreWebView2ContextMenuItem **out )
{
    static LONG next_command_id = APP_MENU_COMMAND_FIRST;
    struct context_menu_item *item;
    if (!out) return E_POINTER;
    if (!label) return E_INVALIDARG;
    if (!(item = calloc( 1, sizeof(*item) ))) return E_OUTOFMEMORY;
    item->iface.lpVtbl = &context_menu_item_vtbl;
    item->ref = 1;
    item->label = wcsdup( label );
    item->name = wcsdup( L"custom" );
    item->shortcut = wcsdup( L"" );
    item->icon = icon;
    if (icon) IStream_AddRef( icon );
    item->command_id = command_id >= 0 ? command_id : InterlockedIncrement( &next_command_id );
    item->kind = kind;
    item->enabled = TRUE;
    event_list_init( &item->custom_selected );
    if (!item->label || !item->name || !item->shortcut)
    {
        ICoreWebView2ContextMenuItem_Release( &item->iface );
        return E_OUTOFMEMORY;
    }
    *out = &item->iface;
    return S_OK;
}

struct context_menu_target
{
    ICoreWebView2ContextMenuTarget iface;
    LONG ref;
    COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND kind;
    BOOL editable, main_frame, has_link_uri, has_link_text, has_source_uri, has_selection;
    WCHAR *page_uri, *frame_uri, *link_uri, *link_text, *source_uri, *selection_text;
};

static inline struct context_menu_target *impl_from_ICoreWebView2ContextMenuTarget(
        ICoreWebView2ContextMenuTarget *iface )
{
    return CONTAINING_RECORD( iface, struct context_menu_target, iface );
}

IMPLEMENT_UNKNOWN( context_menu_target, ICoreWebView2ContextMenuTarget,
{
    free( object->page_uri );
    free( object->frame_uri );
    free( object->link_uri );
    free( object->link_text );
    free( object->source_uri );
    free( object->selection_text );
}, &IID_ICoreWebView2ContextMenuTarget )

static HRESULT STDMETHODCALLTYPE context_menu_target_get_Kind( ICoreWebView2ContextMenuTarget *iface,
        COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuTarget( iface )->kind;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_IsEditable( ICoreWebView2ContextMenuTarget *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuTarget( iface )->editable;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_IsRequestedForMainFrame(
        ICoreWebView2ContextMenuTarget *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuTarget( iface )->main_frame;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_PageUri( ICoreWebView2ContextMenuTarget *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ContextMenuTarget( iface )->page_uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_FrameUri( ICoreWebView2ContextMenuTarget *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ContextMenuTarget( iface )->frame_uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_HasLinkUri( ICoreWebView2ContextMenuTarget *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuTarget( iface )->has_link_uri;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_LinkUri( ICoreWebView2ContextMenuTarget *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ContextMenuTarget( iface )->link_uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_HasLinkText( ICoreWebView2ContextMenuTarget *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuTarget( iface )->has_link_text;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_LinkText( ICoreWebView2ContextMenuTarget *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ContextMenuTarget( iface )->link_text );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_HasSourceUri( ICoreWebView2ContextMenuTarget *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuTarget( iface )->has_source_uri;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_SourceUri( ICoreWebView2ContextMenuTarget *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ContextMenuTarget( iface )->source_uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_HasSelection( ICoreWebView2ContextMenuTarget *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuTarget( iface )->has_selection;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_target_get_SelectionText( ICoreWebView2ContextMenuTarget *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2ContextMenuTarget( iface )->selection_text );
    return *value ? S_OK : E_OUTOFMEMORY;
}

#include "extra_context_menu_target_vtbl.h"

struct context_menu_args
{
    ICoreWebView2ContextMenuRequestedEventArgs iface;
    LONG ref;
    struct context_menu_collection *items;
    struct context_menu_target *target;
    POINT location;
    INT32 selected_command_id;
    BOOL handled;
    struct completion completion;
    void (*done)( void *, BOOL, INT32, ICoreWebView2ContextMenuRequestedEventArgs * );
    void *context;
};

static inline struct context_menu_args *impl_from_ICoreWebView2ContextMenuRequestedEventArgs(
        ICoreWebView2ContextMenuRequestedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct context_menu_args, iface );
}

IMPLEMENT_UNKNOWN( context_menu_args, ICoreWebView2ContextMenuRequestedEventArgs,
{
    if (object->items) ICoreWebView2ContextMenuItemCollection_Release( &object->items->iface );
    if (object->target) ICoreWebView2ContextMenuTarget_Release( &object->target->iface );
}, &IID_ICoreWebView2ContextMenuRequestedEventArgs )

static HRESULT STDMETHODCALLTYPE context_menu_args_get_MenuItems(
        ICoreWebView2ContextMenuRequestedEventArgs *iface, ICoreWebView2ContextMenuItemCollection **value )
{
    struct context_menu_args *args = impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = &args->items->iface;
    ICoreWebView2ContextMenuItemCollection_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_args_get_ContextMenuTarget(
        ICoreWebView2ContextMenuRequestedEventArgs *iface, ICoreWebView2ContextMenuTarget **value )
{
    struct context_menu_args *args = impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = &args->target->iface;
    ICoreWebView2ContextMenuTarget_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_args_get_Location( ICoreWebView2ContextMenuRequestedEventArgs *iface,
        POINT *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface )->location;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_args_get_SelectedCommandId(
        ICoreWebView2ContextMenuRequestedEventArgs *iface, INT32 *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface )->selected_command_id;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_args_put_SelectedCommandId(
        ICoreWebView2ContextMenuRequestedEventArgs *iface, INT32 value )
{
    impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface )->selected_command_id = value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_args_get_Handled( ICoreWebView2ContextMenuRequestedEventArgs *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface )->handled;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_args_put_Handled( ICoreWebView2ContextMenuRequestedEventArgs *iface, BOOL value )
{
    impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface )->handled = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE context_menu_args_GetDeferral( ICoreWebView2ContextMenuRequestedEventArgs *iface,
        ICoreWebView2Deferral **deferral )
{
    struct context_menu_args *args = impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

#include "extra_context_menu_args_vtbl.h"

static BOOL context_menu_read_u32( const BYTE **cursor, const BYTE *end, UINT32 *value )
{
    if ((size_t)(end - *cursor) < 4) return FALSE;
    memcpy( value, *cursor, 4 );
    *cursor += 4;
    return TRUE;
}

static struct context_menu_item *context_menu_find_item( struct context_menu_collection *coll, INT32 command_id )
{
    UINT i;
    struct context_menu_item *found;

    if (!coll) return NULL;
    for (i = 0; i < coll->count; i++)
    {
        if (!coll->items[i]) continue;
        if (coll->items[i]->command_id == command_id) return coll->items[i];
        if ((found = context_menu_find_item( coll->items[i]->children, command_id ))) return found;
    }
    return NULL;
}

static const WCHAR *context_menu_item_name( const struct context_menu_item *item )
{
    static const WCHAR other[] = L"other";   /* one WebView2 has no name for */
    if (item->kind == COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_SEPARATOR) return other;
    switch (item->command_id)
    {
    case 100: return L"back";
    case 101: return L"forward";
    case 102: case 103: return L"reload";
    case 104: return L"stop";
    case 110: return L"undo";
    case 111: return L"redo";
    case 112: return L"cut";
    case 113: return L"copy";
    case 114: return L"paste";
    case 115: return L"pasteAndMatchStyle";
    case 116: return L"delete";
    case 117: return L"selectAll";
    case 130: return L"find";
    case 131: return L"print";
    case 132: return L"viewSource";
    /* Chromium's own numbers (cef_command_ids.h) */
    case 33000: return L"back";
    case 33001: return L"forward";
    case 33002: return L"reload";
    case 35003: return L"print";
    case 35004: return L"saveAs";
    case 50101: return L"openLinkInNewWindow";
    case 50103: return L"saveLinkAs";
    case 50104: return L"copyLinkLocation";
    case 50120: return L"saveImageAs";
    case 50121: return L"copyImageLocation";
    case 50122: return L"copyImage";
    case 50131: return L"saveMediaAs";
    case 50132: return L"copyMediaLocation";
    case 50150: return L"copy";
    case 50151: return L"cut";
    case 50152: return L"paste";
    case 50154: return L"undo";
    case 50155: return L"redo";
    case 50156: return L"selectAll";
    case 50157: return L"pasteAndMatchStyle";
    case 50162: return L"inspectElement";
    case 50220: return L"emoji";
    case 51034: return L"createQrCode";
    default: return other;
    }
}

static BOOL context_menu_parse_items( const BYTE **cursor, const BYTE *end,
                                      struct context_menu_collection *collection )
{
    UINT32 count, i, command_id, kind, flags, length, child_count;
    const BYTE *label_bytes;
    WCHAR *label = NULL;
    struct context_menu_item *item;
    struct context_menu_collection *children = NULL;
    const WCHAR *name;

    if (!context_menu_read_u32( cursor, end, &count )) return FALSE;
    if (count > 4096) return FALSE;
    for (i = 0; i < count; i++)
    {
        if (!context_menu_read_u32( cursor, end, &command_id ) ||
            !context_menu_read_u32( cursor, end, &kind ) ||
            !context_menu_read_u32( cursor, end, &flags ) ||
            !context_menu_read_u32( cursor, end, &length )) return FALSE;
        if ((size_t)(end - *cursor) < length) return FALSE;
        label_bytes = *cursor;
        *cursor += length;
        label = utf8_to_wstr( (const char *)label_bytes, length );
        if (!label) return FALSE;
        if (kind > COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_SUBMENU) kind = COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND;
        {
            ICoreWebView2ContextMenuItem *created = NULL;
            if (FAILED(context_menu_item_create( label, NULL, (COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND)kind,
                                                (INT32)command_id, &created )))
            {
                free( label );
                return FALSE;
            }
            item = impl_from_ICoreWebView2ContextMenuItem( created );
        }
        free( label );
        label = NULL;
        item->enabled = !!(flags & 1);
        item->checked = !!(flags & 2);
        name = context_menu_item_name( item );
        free( item->name );
        item->name = wcsdup( name );
        if (!item->name) { ICoreWebView2ContextMenuItem_Release( &item->iface ); return FALSE; }
        if ((size_t)(end - *cursor) < 4) { ICoreWebView2ContextMenuItem_Release( &item->iface ); return FALSE; }
        memcpy( &child_count, *cursor, 4 );
        if (child_count)
        {
            if (!(children = context_menu_collection_create())) { ICoreWebView2ContextMenuItem_Release( &item->iface ); return FALSE; }
            if (!context_menu_parse_items( cursor, end, children ))
            {
                ICoreWebView2ContextMenuItemCollection_Release( &children->iface );
                ICoreWebView2ContextMenuItem_Release( &item->iface );
                return FALSE;
            }
            if (item->children) ICoreWebView2ContextMenuItemCollection_Release( &item->children->iface );
            item->children = children;
        }
        else *cursor += 4;
        if (FAILED(ICoreWebView2ContextMenuItemCollection_InsertValueAtIndex( &collection->iface,
                collection->count, &item->iface )))
        {
            ICoreWebView2ContextMenuItem_Release( &item->iface );
            return FALSE;
        }
        ICoreWebView2ContextMenuItem_Release( &item->iface );
    }
    return TRUE;
}

struct menu_blob
{
    BYTE *data;
    UINT size, capacity;
};

static void menu_blob_put( struct menu_blob *b, const void *data, UINT size )
{
    if (b->size + size > b->capacity)
    {
        UINT capacity = max( b->capacity * 2, b->size + size + 64 );
        BYTE *grown = realloc( b->data, capacity );
        if (!grown) return;
        b->data = grown;
        b->capacity = capacity;
    }
    memcpy( b->data + b->size, data, size );
    b->size += size;
}

static void menu_blob_u32( struct menu_blob *b, UINT32 value )
{
    menu_blob_put( b, &value, 4 );
}

static void menu_blob_serialize_collection( struct context_menu_collection *coll, struct menu_blob *b )
{
    UINT i;
    if (!coll) { menu_blob_u32( b, 0 ); return; }
    menu_blob_u32( b, coll->count );
    for (i = 0; i < coll->count; i++)
    {
        struct context_menu_item *item = coll->items[i];
        char *label;
        UINT len;
        if (!item) continue;
        menu_blob_u32( b, (UINT32)item->command_id );
        menu_blob_u32( b, (UINT32)item->kind );
        menu_blob_u32( b, (item->enabled ? 1u : 0u) | (item->checked ? 2u : 0u) );
        label = wstr_to_utf8( item->label ? item->label : L"" );
        len = label ? strlen( label ) : 0;
        menu_blob_u32( b, len );
        if (len) menu_blob_put( b, label, len );
        free( label );
        menu_blob_serialize_collection( item->children, b );
    }
}

BYTE *context_menu_args_serialize_items( ICoreWebView2ContextMenuRequestedEventArgs *iface, UINT *size )
{
    struct context_menu_args *args = impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface );
    struct menu_blob b = {0};
    if (size) *size = 0;
    if (!args || !args->items) return NULL;
    menu_blob_serialize_collection( args->items, &b );
    if (!b.data) return NULL;
    if (size) *size = b.size;
    return b.data;
}

struct menu_snapshot
{
    ICoreWebView2ContextMenuItem **items;
    UINT count, capacity;
};

static void menu_snapshot_collection( struct menu_snapshot *snap, struct context_menu_collection *coll )
{
    UINT i;
    if (!coll) return;
    for (i = 0; i < coll->count; i++)
    {
        struct context_menu_item *item = coll->items[i];
        if (!item) continue;
        if (snap->count == snap->capacity)
        {
            UINT capacity = snap->capacity ? snap->capacity * 2 : 8;
            ICoreWebView2ContextMenuItem **grown = realloc( snap->items, capacity * sizeof(*grown) );
            if (!grown) return;
            snap->items = grown;
            snap->capacity = capacity;
        }
        ICoreWebView2ContextMenuItem_AddRef( &item->iface );
        snap->items[snap->count++] = &item->iface;
        menu_snapshot_collection( snap, item->children );
    }
}

HRESULT context_menu_args_snapshot_items( ICoreWebView2ContextMenuRequestedEventArgs *iface,
        ICoreWebView2ContextMenuItem ***items, UINT *count )
{
    struct context_menu_args *args = impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface );
    struct menu_snapshot snap = {0};
    if (!items || !count) return E_POINTER;
    *items = NULL;
    *count = 0;
    if (args && args->items) menu_snapshot_collection( &snap, args->items );
    *items = snap.items;
    *count = snap.count;
    return S_OK;
}

void context_menu_item_invoke_selected( ICoreWebView2ContextMenuItem *iface )
{
    if (!iface) return;
    event_invoke( &impl_from_ICoreWebView2ContextMenuItem( iface )->custom_selected, (IUnknown *)iface, NULL );
}

static void context_menu_completion_done( struct completion *completion )
{
    struct context_menu_args *args = CONTAINING_RECORD( completion, struct context_menu_args, completion );
    if (args->handled && args->selected_command_id >= 0 && args->items)
    {
        struct context_menu_item *item = context_menu_find_item( args->items, args->selected_command_id );
        if (item) event_invoke( &item->custom_selected, (IUnknown *)&item->iface, NULL );
    }
    if (args->done) args->done( args->context, args->handled, args->selected_command_id, &args->iface );
    ICoreWebView2ContextMenuRequestedEventArgs_Release( &args->iface );
}

HRESULT context_menu_args_create( POINT location, const WCHAR *page_uri, const WCHAR *frame_uri,
        BOOL editable, BOOL main_frame, const WCHAR *link_uri, const WCHAR *link_text,
        const WCHAR *source_uri, const WCHAR *selection_text, int media_type,
        const void *menu_items, UINT menu_items_size,
        void (*done)( void *, BOOL, INT32, ICoreWebView2ContextMenuRequestedEventArgs * ), void *context,
        ICoreWebView2ContextMenuRequestedEventArgs **out )
{
    struct context_menu_args *args;
    struct context_menu_target *target;

    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    if (!(target = calloc( 1, sizeof(*target) )))
    {
        free( args );
        return E_OUTOFMEMORY;
    }
    target->iface.lpVtbl = &context_menu_target_vtbl;
    target->ref = 1;
    target->kind = COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_PAGE;
    target->editable = editable;
    target->main_frame = main_frame;
    target->page_uri = wcsdup( page_uri ? page_uri : L"" );
    target->frame_uri = wcsdup( frame_uri ? frame_uri : L"" );
    target->link_uri = wcsdup( link_uri ? link_uri : L"" );
    target->link_text = wcsdup( link_text ? link_text : L"" );
    target->source_uri = wcsdup( source_uri ? source_uri : L"" );
    target->selection_text = wcsdup( selection_text ? selection_text : L"" );
    target->has_link_uri = link_uri && *link_uri;
    target->has_link_text = link_text && *link_text;
    target->has_source_uri = source_uri && *source_uri;
    target->has_selection = selection_text && *selection_text;
    if (target->has_selection)
        target->kind = COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_SELECTED_TEXT;
    else if (media_type == 1)  /* CEF CM_MEDIATYPE_IMAGE */
        target->kind = COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_IMAGE;
    else if (media_type == 2)  /* CEF CM_MEDIATYPE_VIDEO */
        target->kind = COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_VIDEO;
    else if (media_type == 3)  /* CEF CM_MEDIATYPE_AUDIO */
        target->kind = COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_AUDIO;

    args->iface.lpVtbl = &context_menu_args_vtbl;
    args->ref = 2;
    args->items = context_menu_collection_create();
    args->target = target;
    args->location = location;
    args->selected_command_id = -1;
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = context_menu_completion_done;
    if (!args->items || !target->page_uri || !target->frame_uri || !target->link_uri ||
        !target->link_text || !target->source_uri || !target->selection_text)
    {
        ICoreWebView2ContextMenuRequestedEventArgs_Release( &args->iface );
        return E_OUTOFMEMORY;
    }
    if (menu_items && menu_items_size)
    {
        const BYTE *cursor = menu_items, *end = cursor + menu_items_size;
        if (!context_menu_parse_items( &cursor, end, args->items )) {
            ICoreWebView2ContextMenuRequestedEventArgs_Release( &args->iface );
            return E_INVALIDARG;
        }
    }
    *out = &args->iface;
    return S_OK;
}

void context_menu_args_complete( ICoreWebView2ContextMenuRequestedEventArgs *iface )
{
    struct context_menu_args *args = impl_from_ICoreWebView2ContextMenuRequestedEventArgs( iface );
    completion_done( &args->completion );
}

/* BasicAuthenticationResponse and RequestedEventArgs */

struct basic_auth_response
{
    ICoreWebView2BasicAuthenticationResponse iface;
    LONG ref;
    WCHAR *user_name, *password;
};

static inline struct basic_auth_response *impl_from_ICoreWebView2BasicAuthenticationResponse(
        ICoreWebView2BasicAuthenticationResponse *iface )
{
    return CONTAINING_RECORD( iface, struct basic_auth_response, iface );
}

IMPLEMENT_UNKNOWN( basic_auth_response, ICoreWebView2BasicAuthenticationResponse,
{
    free( object->user_name );
    free( object->password );
}, &IID_ICoreWebView2BasicAuthenticationResponse )

static HRESULT STDMETHODCALLTYPE basic_auth_response_get_UserName( ICoreWebView2BasicAuthenticationResponse *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2BasicAuthenticationResponse( iface )->user_name );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE basic_auth_response_put_UserName( ICoreWebView2BasicAuthenticationResponse *iface,
        LPCWSTR value )
{
    struct basic_auth_response *r = impl_from_ICoreWebView2BasicAuthenticationResponse( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( r->user_name ); r->user_name = copy;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE basic_auth_response_get_Password( ICoreWebView2BasicAuthenticationResponse *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2BasicAuthenticationResponse( iface )->password );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE basic_auth_response_put_Password( ICoreWebView2BasicAuthenticationResponse *iface,
        LPCWSTR value )
{
    struct basic_auth_response *r = impl_from_ICoreWebView2BasicAuthenticationResponse( iface );
    WCHAR *copy = wcsdup( value ? value : L"" );
    if (!copy) return E_OUTOFMEMORY;
    free( r->password ); r->password = copy;
    return S_OK;
}

#include "extra_basic_auth_response_vtbl.h"

struct basic_auth_args
{
    ICoreWebView2BasicAuthenticationRequestedEventArgs iface;
    LONG ref;
    WCHAR *uri, *challenge;
    struct basic_auth_response *response;
    BOOL cancel;
    struct completion completion;
    void (*done)( void *, BOOL, const WCHAR *, const WCHAR * );
    void *context;
};

static inline struct basic_auth_args *impl_from_ICoreWebView2BasicAuthenticationRequestedEventArgs(
        ICoreWebView2BasicAuthenticationRequestedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct basic_auth_args, iface );
}

IMPLEMENT_UNKNOWN( basic_auth_args, ICoreWebView2BasicAuthenticationRequestedEventArgs,
{
    free( object->uri );
    free( object->challenge );
    if (object->response) ICoreWebView2BasicAuthenticationResponse_Release( &object->response->iface );
}, &IID_ICoreWebView2BasicAuthenticationRequestedEventArgs )

static HRESULT STDMETHODCALLTYPE basic_auth_args_get_Uri( ICoreWebView2BasicAuthenticationRequestedEventArgs *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2BasicAuthenticationRequestedEventArgs( iface )->uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE basic_auth_args_get_Challenge(
        ICoreWebView2BasicAuthenticationRequestedEventArgs *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2BasicAuthenticationRequestedEventArgs( iface )->challenge );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE basic_auth_args_get_Response(
        ICoreWebView2BasicAuthenticationRequestedEventArgs *iface, ICoreWebView2BasicAuthenticationResponse **value )
{
    struct basic_auth_args *args = impl_from_ICoreWebView2BasicAuthenticationRequestedEventArgs( iface );
    if (!value) return E_POINTER;
    *value = &args->response->iface;
    ICoreWebView2BasicAuthenticationResponse_AddRef( *value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE basic_auth_args_get_Cancel( ICoreWebView2BasicAuthenticationRequestedEventArgs *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2BasicAuthenticationRequestedEventArgs( iface )->cancel;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE basic_auth_args_put_Cancel( ICoreWebView2BasicAuthenticationRequestedEventArgs *iface,
        BOOL value )
{
    impl_from_ICoreWebView2BasicAuthenticationRequestedEventArgs( iface )->cancel = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE basic_auth_args_GetDeferral( ICoreWebView2BasicAuthenticationRequestedEventArgs *iface,
        ICoreWebView2Deferral **deferral )
{
    struct basic_auth_args *args = impl_from_ICoreWebView2BasicAuthenticationRequestedEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

#include "extra_basic_auth_args_vtbl.h"

static void basic_auth_completion_done( struct completion *completion )
{
    struct basic_auth_args *args = CONTAINING_RECORD( completion, struct basic_auth_args, completion );
    args->done( args->context, args->cancel, args->response->user_name, args->response->password );
    ICoreWebView2BasicAuthenticationRequestedEventArgs_Release( &args->iface );
}

HRESULT basic_auth_args_create( const WCHAR *uri, const WCHAR *challenge,
        void (*done)( void *, BOOL, const WCHAR *, const WCHAR * ), void *context,
        ICoreWebView2BasicAuthenticationRequestedEventArgs **out )
{
    struct basic_auth_args *args;
    struct basic_auth_response *response;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    if (!(response = calloc( 1, sizeof(*response) ))) { free( args ); return E_OUTOFMEMORY; }
    response->iface.lpVtbl = &basic_auth_response_vtbl;
    response->ref = 1;
    response->user_name = wcsdup( L"" );
    response->password = wcsdup( L"" );
    args->iface.lpVtbl = &basic_auth_args_vtbl;
    args->ref = 2;
    args->uri = wcsdup( uri ? uri : L"" );
    args->challenge = wcsdup( challenge ? challenge : L"" );
    args->response = response;
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = basic_auth_completion_done;
    if (!response->user_name || !response->password || !args->uri || !args->challenge)
    {
        ICoreWebView2BasicAuthenticationRequestedEventArgs_Release( &args->iface );
        return E_OUTOFMEMORY;
    }
    *out = &args->iface;
    return S_OK;
}

void basic_auth_args_complete( ICoreWebView2BasicAuthenticationRequestedEventArgs *iface )
{
    completion_done( &impl_from_ICoreWebView2BasicAuthenticationRequestedEventArgs( iface )->completion );
}

/* LaunchingExternalUriSchemeEventArgs */

struct external_uri_args
{
    ICoreWebView2LaunchingExternalUriSchemeEventArgs iface;
    LONG ref;
    WCHAR *uri, *origin;
    BOOL user_initiated, cancel;
    struct completion completion;
    void (*done)( void *, BOOL );
    void *context;
};

static inline struct external_uri_args *impl_from_ICoreWebView2LaunchingExternalUriSchemeEventArgs(
        ICoreWebView2LaunchingExternalUriSchemeEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct external_uri_args, iface );
}

IMPLEMENT_UNKNOWN( external_uri_args, ICoreWebView2LaunchingExternalUriSchemeEventArgs,
{
    free( object->uri );
    free( object->origin );
}, &IID_ICoreWebView2LaunchingExternalUriSchemeEventArgs )

static HRESULT STDMETHODCALLTYPE external_uri_args_get_Uri( ICoreWebView2LaunchingExternalUriSchemeEventArgs *iface,
        LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2LaunchingExternalUriSchemeEventArgs( iface )->uri );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE external_uri_args_get_InitiatingOrigin(
        ICoreWebView2LaunchingExternalUriSchemeEventArgs *iface, LPWSTR *value )
{
    if (!value) return E_POINTER;
    *value = wcsdup_co( impl_from_ICoreWebView2LaunchingExternalUriSchemeEventArgs( iface )->origin );
    return *value ? S_OK : E_OUTOFMEMORY;
}

static HRESULT STDMETHODCALLTYPE external_uri_args_get_IsUserInitiated(
        ICoreWebView2LaunchingExternalUriSchemeEventArgs *iface, BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2LaunchingExternalUriSchemeEventArgs( iface )->user_initiated;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE external_uri_args_get_Cancel( ICoreWebView2LaunchingExternalUriSchemeEventArgs *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2LaunchingExternalUriSchemeEventArgs( iface )->cancel;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE external_uri_args_put_Cancel( ICoreWebView2LaunchingExternalUriSchemeEventArgs *iface,
        BOOL value )
{
    impl_from_ICoreWebView2LaunchingExternalUriSchemeEventArgs( iface )->cancel = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE external_uri_args_GetDeferral(
        ICoreWebView2LaunchingExternalUriSchemeEventArgs *iface, ICoreWebView2Deferral **deferral )
{
    struct external_uri_args *args = impl_from_ICoreWebView2LaunchingExternalUriSchemeEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, deferral );
}

#include "extra_external_uri_vtbl.h"

static void external_uri_completion_done( struct completion *completion )
{
    struct external_uri_args *args = CONTAINING_RECORD( completion, struct external_uri_args, completion );
    args->done( args->context, args->cancel );
    ICoreWebView2LaunchingExternalUriSchemeEventArgs_Release( &args->iface );
}

HRESULT external_uri_args_create( const WCHAR *uri, const WCHAR *origin, BOOL user_initiated,
        void (*done)( void *, BOOL ), void *context,
        ICoreWebView2LaunchingExternalUriSchemeEventArgs **out )
{
    struct external_uri_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->iface.lpVtbl = &external_uri_args_vtbl;
    args->ref = 2;
    args->uri = wcsdup( uri ? uri : L"" );
    args->origin = wcsdup( origin ? origin : L"" );
    args->user_initiated = user_initiated;
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = external_uri_completion_done;
    if (!args->uri || !args->origin) { ICoreWebView2LaunchingExternalUriSchemeEventArgs_Release( &args->iface ); return E_OUTOFMEMORY; }
    *out = &args->iface;
    return S_OK;
}

void external_uri_args_complete( ICoreWebView2LaunchingExternalUriSchemeEventArgs *iface )
{
    completion_done( &impl_from_ICoreWebView2LaunchingExternalUriSchemeEventArgs( iface )->completion );
}

/* NonClientRegionChangedEventArgs */

struct non_client_region_args
{
    ICoreWebView2NonClientRegionChangedEventArgs iface;
    LONG ref;
    COREWEBVIEW2_NON_CLIENT_REGION_KIND kind;
};

static inline struct non_client_region_args *impl_from_ICoreWebView2NonClientRegionChangedEventArgs(
        ICoreWebView2NonClientRegionChangedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct non_client_region_args, iface );
}

IMPLEMENT_UNKNOWN( non_client_region_args, ICoreWebView2NonClientRegionChangedEventArgs, {},
                   &IID_ICoreWebView2NonClientRegionChangedEventArgs )

static HRESULT STDMETHODCALLTYPE non_client_region_args_get_RegionKind(
        ICoreWebView2NonClientRegionChangedEventArgs *iface, COREWEBVIEW2_NON_CLIENT_REGION_KIND *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2NonClientRegionChangedEventArgs( iface )->kind;
    return S_OK;
}

#include "extra_non_client_region_vtbl.h"

HRESULT non_client_region_args_create( COREWEBVIEW2_NON_CLIENT_REGION_KIND kind,
        ICoreWebView2NonClientRegionChangedEventArgs **out )
{
    struct non_client_region_args *args;
    if (!out) return E_POINTER;
    if (!(args = calloc( 1, sizeof(*args) ))) return E_OUTOFMEMORY;
    args->iface.lpVtbl = &non_client_region_args_vtbl;
    args->ref = 1;
    args->kind = kind;
    *out = &args->iface;
    return S_OK;
}
