/*
 * Minimal UI Automation provider returned by
 * ICoreWebView2Environment4::GetAutomationProviderForWindow.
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
#include "uiautomationcore.h"

WINE_DEFAULT_DEBUG_CHANNEL(webview2);

struct automation_provider
{
    IRawElementProviderSimple iface;
    LONG ref;
    HWND hwnd;
};

static inline struct automation_provider *impl_from_IRawElementProviderSimple( IRawElementProviderSimple *iface )
{
    return CONTAINING_RECORD( iface, struct automation_provider, iface );
}

static const IID provider_iid = {0xd6dd68d1, 0x86fd, 0x4332, {0x86, 0x66, 0x9a, 0xbe, 0xde, 0xa2, 0xd2, 0x4c}};

static HRESULT STDMETHODCALLTYPE provider_QueryInterface( IRawElementProviderSimple *iface, REFIID iid, void **out )
{
    if (!out) return E_POINTER;
    if (IsEqualIID( iid, &IID_IUnknown ) || IsEqualIID( iid, &provider_iid ))
    {
        *out = iface;
        IRawElementProviderSimple_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE provider_AddRef( IRawElementProviderSimple *iface )
{
    return InterlockedIncrement( &impl_from_IRawElementProviderSimple( iface )->ref );
}

static ULONG STDMETHODCALLTYPE provider_Release( IRawElementProviderSimple *iface )
{
    struct automation_provider *provider = impl_from_IRawElementProviderSimple( iface );
    ULONG ref = InterlockedDecrement( &provider->ref );
    if (!ref) free( provider );
    return ref;
}

static HRESULT STDMETHODCALLTYPE provider_get_ProviderOptions( IRawElementProviderSimple *iface,
        enum ProviderOptions *value )
{
    (void)iface;
    if (!value) return E_POINTER;
    *value = (enum ProviderOptions)(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE provider_GetPatternProvider( IRawElementProviderSimple *iface,
        PATTERNID pattern_id, IUnknown **value )
{
    (void)iface; (void)pattern_id;
    if (!value) return E_POINTER;
    *value = NULL;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE provider_GetPropertyValue( IRawElementProviderSimple *iface,
        PROPERTYID property_id, VARIANT *value )
{
    (void)iface; (void)property_id;
    if (!value) return E_POINTER;
    VariantInit( value );
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE provider_get_HostRawElementProvider( IRawElementProviderSimple *iface,
        IRawElementProviderSimple **value )
{
    (void)iface;
    if (!value) return E_POINTER;
    *value = NULL;
    return S_OK;
}

static const IRawElementProviderSimpleVtbl provider_vtbl =
{
    provider_QueryInterface,
    provider_AddRef,
    provider_Release,
    provider_get_ProviderOptions,
    provider_GetPatternProvider,
    provider_GetPropertyValue,
    provider_get_HostRawElementProvider,
};

HRESULT automation_provider_create( HWND hwnd, IUnknown **out )
{
    struct automation_provider *provider;
    if (!out) return E_POINTER;
    if (!(provider = calloc( 1, sizeof(*provider) ))) return E_OUTOFMEMORY;
    provider->iface.lpVtbl = &provider_vtbl;
    provider->ref = 1;
    provider->hwnd = hwnd;
    *out = (IUnknown *)&provider->iface;
    return S_OK;
}
