/*
 * ScreenCaptureStarting of ICoreWebView2_27 and ICoreWebView2Frame6: raised when a page
 * asks for the screen (getDisplayMedia), before the browser asks for the permission.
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

struct capture_args
{
    ICoreWebView2ScreenCaptureStartingEventArgs iface;
    LONG ref;
    BOOL cancel, handled;
    WCHAR *frame_name, *frame_source;
    struct completion completion;
    void (*done)( void *context, BOOL cancel );
    void *context;
};

static inline struct capture_args *impl_from_ICoreWebView2ScreenCaptureStartingEventArgs(
        ICoreWebView2ScreenCaptureStartingEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct capture_args, iface );
}

IMPLEMENT_UNKNOWN( capture_args, ICoreWebView2ScreenCaptureStartingEventArgs,
{
    free( object->frame_name );
    free( object->frame_source );
}, &IID_ICoreWebView2ScreenCaptureStartingEventArgs )

static HRESULT STDMETHODCALLTYPE capture_args_get_Cancel( ICoreWebView2ScreenCaptureStartingEventArgs *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ScreenCaptureStartingEventArgs( iface )->cancel;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE capture_args_put_Cancel( ICoreWebView2ScreenCaptureStartingEventArgs *iface,
        BOOL value )
{
    impl_from_ICoreWebView2ScreenCaptureStartingEventArgs( iface )->cancel = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE capture_args_get_Handled( ICoreWebView2ScreenCaptureStartingEventArgs *iface,
        BOOL *value )
{
    if (!value) return E_POINTER;
    *value = impl_from_ICoreWebView2ScreenCaptureStartingEventArgs( iface )->handled;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE capture_args_put_Handled( ICoreWebView2ScreenCaptureStartingEventArgs *iface,
        BOOL value )
{
    impl_from_ICoreWebView2ScreenCaptureStartingEventArgs( iface )->handled = !!value;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE capture_args_get_OriginalSourceFrameInfo(
        ICoreWebView2ScreenCaptureStartingEventArgs *iface, ICoreWebView2FrameInfo **value )
{
    struct capture_args *args = impl_from_ICoreWebView2ScreenCaptureStartingEventArgs( iface );
    if (!value) return E_POINTER;
    return frame_info_create( args->frame_name, args->frame_source, value );
}

static HRESULT STDMETHODCALLTYPE capture_args_GetDeferral( ICoreWebView2ScreenCaptureStartingEventArgs *iface,
        ICoreWebView2Deferral **value )
{
    struct capture_args *args = impl_from_ICoreWebView2ScreenCaptureStartingEventArgs( iface );
    return deferral_create( &args->completion, (IUnknown *)iface, value );
}

#include "capture_args_vtbl.h"

static void capture_args_complete( struct completion *completion )
{
    struct capture_args *args = CONTAINING_RECORD( completion, struct capture_args, completion );
    args->done( args->context, args->cancel );
    ICoreWebView2ScreenCaptureStartingEventArgs_Release( &args->iface );
}

/* Raises the frame's event, then, unless a frame handler set Handled, the WebView's; done
 * runs when the handlers and their deferrals finished. */
void screen_capture_starting( struct list *frames, UINT32 frame_id, struct event_list *webview_event,
                              IUnknown *sender, const WCHAR *frame_name, const WCHAR *frame_source,
                              void (*done)( void *context, BOOL cancel ), void *context )
{
    struct capture_args *args = calloc( 1, sizeof(*args) );

    if (!args || !(args->frame_name = wcsdup( frame_name ? frame_name : L"" )) ||
        !(args->frame_source = wcsdup( frame_source ? frame_source : L"" )))
    {
        if (args) free( args->frame_name );
        free( args );
        done( context, FALSE );
        return;
    }
    args->iface.lpVtbl = &capture_args_vtbl;
    args->ref = 2;   /* one for completion */
    args->done = done;
    args->context = context;
    args->completion.pending = 1;
    args->completion.complete = capture_args_complete;
    if (frame_id) frame_obj_screen_capture_starting( frames, frame_id, (IUnknown *)&args->iface );
    if (!args->handled) event_invoke( webview_event, sender, (IUnknown *)&args->iface );
    completion_done( &args->completion );
}
