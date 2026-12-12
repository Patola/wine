/* WinRT Windows.Media.Core.MediaSource Implementation
 *
 * Copyright 2026 Cláudio 'Patola' Sampaio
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

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mediaplayer);

struct media_source
{
    IMediaSource2 IMediaSource2_iface;
    IMediaSource IMediaSource_iface;
    IMediaPlaybackSource IMediaPlaybackSource_iface;
    IClosable IClosable_iface;
    LONG ref;

    IAdaptiveMediaSource *adaptive;
    IUriRuntimeClass *uri;
    BOOL closed;

    struct list open_operation_completed_handlers;
};

static inline struct media_source *impl_from_IMediaSource2( IMediaSource2 *iface )
{
    return CONTAINING_RECORD( iface, struct media_source, IMediaSource2_iface );
}

static HRESULT WINAPI media_source_QueryInterface( IMediaSource2 *iface, REFIID iid, void **out )
{
    struct media_source *impl = impl_from_IMediaSource2( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaSource2 ))
        *out = &impl->IMediaSource2_iface;
    else if (IsEqualGUID( iid, &IID_IMediaSource ))
        *out = &impl->IMediaSource_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlaybackSource ))
        *out = &impl->IMediaPlaybackSource_iface;
    else if (IsEqualGUID( iid, &IID_IClosable ))
        *out = &impl->IClosable_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI media_source_AddRef( IMediaSource2 *iface )
{
    struct media_source *impl = impl_from_IMediaSource2( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI media_source_Release( IMediaSource2 *iface )
{
    struct media_source *impl = impl_from_IMediaSource2( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );

    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );

    if (!ref)
    {
        typed_event_handlers_clear( &impl->open_operation_completed_handlers );
        if (impl->adaptive) IAdaptiveMediaSource_Release( impl->adaptive );
        if (impl->uri) IUriRuntimeClass_Release( impl->uri );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI media_source_GetIids( IMediaSource2 *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_source_GetRuntimeClassName( IMediaSource2 *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Core_MediaSource;
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI media_source_GetTrustLevel( IMediaSource2 *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_source_add_OpenOperationCompleted( IMediaSource2 *iface,
        ITypedEventHandler_MediaSource_MediaSourceOpenOperationCompletedEventArgs *handler, EventRegistrationToken *token )
{
    struct media_source *impl = impl_from_IMediaSource2( iface );
    TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );
    return typed_event_handlers_append( &impl->open_operation_completed_handlers, (ITypedEventHandler_IInspectable_IInspectable *)handler, token );
}

static HRESULT WINAPI media_source_remove_OpenOperationCompleted( IMediaSource2 *iface, EventRegistrationToken token )
{
    struct media_source *impl = impl_from_IMediaSource2( iface );
    TRACE( "iface %p, token %#I64x.\n", iface, token.value );
    return typed_event_handlers_remove( &impl->open_operation_completed_handlers, &token );
}

static HRESULT WINAPI media_source_get_Duration( IMediaSource2 *iface, IReference_TimeSpan **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static HRESULT WINAPI media_source_get_IsOpen( IMediaSource2 *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = FALSE;
    return S_OK;
}

static HRESULT WINAPI media_source_get_CustomProperties( IMediaSource2 *iface, IPropertySet **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_source_get_ExternalTimedTextSources( IMediaSource2 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_source_get_ExternalTimedMetadataTracks( IMediaSource2 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IMediaSource2Vtbl media_source_vtbl =
{
    /* IUnknown methods */
    media_source_QueryInterface,
    media_source_AddRef,
    media_source_Release,
    /* IInspectable methods */
    media_source_GetIids,
    media_source_GetRuntimeClassName,
    media_source_GetTrustLevel,
    /* IMediaSource2 methods */
    media_source_add_OpenOperationCompleted,
    media_source_remove_OpenOperationCompleted,
    media_source_get_CustomProperties,
    media_source_get_Duration,
    media_source_get_IsOpen,
    media_source_get_ExternalTimedTextSources,
    media_source_get_ExternalTimedMetadataTracks,
};

DEFINE_IINSPECTABLE( media_source1, IMediaSource, struct media_source, IMediaSource2_iface )

static const struct IMediaSourceVtbl media_source1_vtbl =
{
    /* IUnknown methods */
    media_source1_QueryInterface,
    media_source1_AddRef,
    media_source1_Release,
    /* IInspectable methods */
    media_source1_GetIids,
    media_source1_GetRuntimeClassName,
    media_source1_GetTrustLevel,
    /* IMediaSource methods */
};

DEFINE_IINSPECTABLE( media_source_playback, IMediaPlaybackSource, struct media_source, IMediaSource2_iface )

static const struct IMediaPlaybackSourceVtbl media_source_playback_vtbl =
{
    /* IUnknown methods */
    media_source_playback_QueryInterface,
    media_source_playback_AddRef,
    media_source_playback_Release,
    /* IInspectable methods */
    media_source_playback_GetIids,
    media_source_playback_GetRuntimeClassName,
    media_source_playback_GetTrustLevel,
    /* IMediaPlaybackSource methods */
};

DEFINE_IINSPECTABLE( media_source_closable, IClosable, struct media_source, IMediaSource2_iface )

static HRESULT WINAPI media_source_closable_Close( IClosable *iface )
{
    struct media_source *impl = impl_from_IClosable( iface );
    TRACE( "iface %p.\n", iface );
    impl->closed = TRUE;
    return S_OK;
}

static const struct IClosableVtbl media_source_closable_vtbl =
{
    /* IUnknown methods */
    media_source_closable_QueryInterface,
    media_source_closable_AddRef,
    media_source_closable_Release,
    /* IInspectable methods */
    media_source_closable_GetIids,
    media_source_closable_GetRuntimeClassName,
    media_source_closable_GetTrustLevel,
    /* IClosable methods */
    media_source_closable_Close,
};

IAdaptiveMediaSource *media_source_get_adaptive( IMediaSource2 *iface )
{
    struct media_source *impl;

    if (!iface || iface->lpVtbl != &media_source_vtbl) return NULL;
    impl = impl_from_IMediaSource2( iface );
    if (impl->adaptive) IAdaptiveMediaSource_AddRef( impl->adaptive );
    return impl->adaptive;
}

static HRESULT media_source_create( IAdaptiveMediaSource *adaptive, IUriRuntimeClass *uri, IMediaSource2 **out )
{
    struct media_source *impl;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IMediaSource2_iface.lpVtbl = &media_source_vtbl;
    impl->IMediaSource_iface.lpVtbl = &media_source1_vtbl;
    impl->IMediaPlaybackSource_iface.lpVtbl = &media_source_playback_vtbl;
    impl->IClosable_iface.lpVtbl = &media_source_closable_vtbl;
    impl->ref = 1;
    list_init( &impl->open_operation_completed_handlers );
    if ((impl->adaptive = adaptive)) IAdaptiveMediaSource_AddRef( adaptive );
    if ((impl->uri = uri)) IUriRuntimeClass_AddRef( uri );

    *out = &impl->IMediaSource2_iface;
    TRACE( "created %p, adaptive %p, uri %s.\n", *out, adaptive, debugstr_uri( uri ) );
    return S_OK;
}

/*
 * Statics
 */

struct media_source_statics
{
    IActivationFactory IActivationFactory_iface;
    IMediaSourceStatics IMediaSourceStatics_iface;
    LONG ref;
};

static inline struct media_source_statics *impl_from_IActivationFactory( IActivationFactory *iface )
{
    return CONTAINING_RECORD( iface, struct media_source_statics, IActivationFactory_iface );
}

static HRESULT WINAPI factory_QueryInterface( IActivationFactory *iface, REFIID iid, void **out )
{
    struct media_source_statics *impl = impl_from_IActivationFactory( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IActivationFactory ))
        *out = &impl->IActivationFactory_iface;
    else if (IsEqualGUID( iid, &IID_IMediaSourceStatics ))
        *out = &impl->IMediaSourceStatics_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI factory_AddRef( IActivationFactory *iface )
{
    struct media_source_statics *impl = impl_from_IActivationFactory( iface );
    return InterlockedIncrement( &impl->ref );
}

static ULONG WINAPI factory_Release( IActivationFactory *iface )
{
    struct media_source_statics *impl = impl_from_IActivationFactory( iface );
    return InterlockedDecrement( &impl->ref );
}

static HRESULT WINAPI factory_GetIids( IActivationFactory *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI factory_GetRuntimeClassName( IActivationFactory *iface, HSTRING *class_name )
{
    FIXME( "iface %p, class_name %p stub!\n", iface, class_name );
    return E_NOTIMPL;
}

static HRESULT WINAPI factory_GetTrustLevel( IActivationFactory *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI factory_ActivateInstance( IActivationFactory *iface, IInspectable **instance )
{
    FIXME( "iface %p, instance %p: MediaSource has no default constructor.\n", iface, instance );
    return E_NOTIMPL;
}

static const struct IActivationFactoryVtbl factory_vtbl =
{
    factory_QueryInterface,
    factory_AddRef,
    factory_Release,
    /* IInspectable methods */
    factory_GetIids,
    factory_GetRuntimeClassName,
    factory_GetTrustLevel,
    /* IActivationFactory methods */
    factory_ActivateInstance,
};

DEFINE_IINSPECTABLE( statics, IMediaSourceStatics, struct media_source_statics, IActivationFactory_iface )

static HRESULT WINAPI statics_CreateFromAdaptiveMediaSource( IMediaSourceStatics *iface, IAdaptiveMediaSource *source, IMediaSource2 **result )
{
    TRACE( "iface %p, source %p, result %p.\n", iface, source, result );
    if (!source) return E_POINTER;
    return media_source_create( source, NULL, result );
}

static HRESULT WINAPI statics_CreateFromUri( IMediaSourceStatics *iface, IUriRuntimeClass *uri, IMediaSource2 **result )
{
    FIXME( "iface %p, uri %s, result %p semi-stub!\n", iface, debugstr_uri( uri ), result );
    if (!uri) return E_POINTER;
    return media_source_create( NULL, uri, result );
}

static HRESULT WINAPI statics_CreateFromMediaStreamSource( IMediaSourceStatics *iface, IInspectable *source, IMediaSource2 **result )
{
    FIXME( "iface %p, source %p, result %p stub!\n", iface, source, result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromMseStreamSource( IMediaSourceStatics *iface, IInspectable *source, IMediaSource2 **result )
{
    FIXME( "iface %p, source %p, result %p stub!\n", iface, source, result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromIMediaSource( IMediaSourceStatics *iface, IMediaSource *source, IMediaSource2 **result )
{
    FIXME( "iface %p, source %p, result %p stub!\n", iface, source, result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromStorageFile( IMediaSourceStatics *iface, IStorageFile *file, IMediaSource2 **result )
{
    FIXME( "iface %p, file %p, result %p stub!\n", iface, file, result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromStream( IMediaSourceStatics *iface, IRandomAccessStream *stream, HSTRING content_type, IMediaSource2 **result )
{
    FIXME( "iface %p, stream %p, content_type %s, result %p stub!\n", iface, stream, debugstr_hstring( content_type ), result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromStreamReference( IMediaSourceStatics *iface, IRandomAccessStreamReference *stream, HSTRING content_type, IMediaSource2 **result )
{
    FIXME( "iface %p, stream %p, content_type %s, result %p stub!\n", iface, stream, debugstr_hstring( content_type ), result );
    return E_NOTIMPL;
}

static const struct IMediaSourceStaticsVtbl statics_vtbl =
{
    /* IUnknown methods */
    statics_QueryInterface,
    statics_AddRef,
    statics_Release,
    /* IInspectable methods */
    statics_GetIids,
    statics_GetRuntimeClassName,
    statics_GetTrustLevel,
    /* IMediaSourceStatics methods */
    statics_CreateFromAdaptiveMediaSource,
    statics_CreateFromMediaStreamSource,
    statics_CreateFromMseStreamSource,
    statics_CreateFromIMediaSource,
    statics_CreateFromStorageFile,
    statics_CreateFromStream,
    statics_CreateFromStreamReference,
    statics_CreateFromUri,
};

static struct media_source_statics media_source_statics =
{
    {&factory_vtbl},
    {&statics_vtbl},
    1,
};

IActivationFactory *media_source_factory = &media_source_statics.IActivationFactory_iface;
