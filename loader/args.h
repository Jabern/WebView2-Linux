/*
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

#ifndef __WINE_WEBVIEW2LOADER_ARGS_H
#define __WINE_WEBVIEW2LOADER_ARGS_H

/* An event that completes once its handlers returned (pending starts at 1) and the
 * deferrals they took completed. */
struct completion
{
    LONG pending;
    void (*complete)( struct completion *completion );
};

void completion_done( struct completion *completion );
HRESULT deferral_create( struct completion *completion, IUnknown *owner, ICoreWebView2Deferral **out );

/* QueryInterface, AddRef and Release of "struct prefix", whose single interface is
 * iface_type, with impl_from_<iface_type>() defined; destroy runs with "object"
 * set before it is freed. */
#define IMPLEMENT_UNKNOWN( prefix, iface_type, destroy, ... ) \
static HRESULT STDMETHODCALLTYPE prefix##_QueryInterface( iface_type *iface, REFIID iid, void **out ) \
{ \
    static const IID *const iids[] = { &IID_IUnknown, __VA_ARGS__ }; \
    unsigned int i; \
    for (i = 0; i < ARRAY_SIZE(iids); i++) \
    { \
        if (!IsEqualIID( iid, iids[i] )) continue; \
        *out = iface; \
        IUnknown_AddRef( (IUnknown *)iface ); \
        return S_OK; \
    } \
    TRACE( "%s not implemented\n", debugstr_guid( iid ) ); \
    *out = NULL; \
    return E_NOINTERFACE; \
} \
static ULONG STDMETHODCALLTYPE prefix##_AddRef( iface_type *iface ) \
{ \
    struct prefix *object = impl_from_##iface_type( iface ); \
    return InterlockedIncrement( &object->ref ); \
} \
static ULONG STDMETHODCALLTYPE prefix##_Release( iface_type *iface ) \
{ \
    struct prefix *object = impl_from_##iface_type( iface ); \
    ULONG ref = InterlockedDecrement( &object->ref ); \
    if (!ref) \
    { \
        destroy \
        free( object ); \
    } \
    return ref; \
}

#endif /* __WINE_WEBVIEW2LOADER_ARGS_H */
