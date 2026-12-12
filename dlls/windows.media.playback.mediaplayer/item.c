/* WinRT Windows.Media.Playback.MediaPlaybackItem Implementation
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

/*
 * Track lists: MediaPlaybackAudioTrackList, MediaPlaybackVideoTrackList and
 * MediaPlaybackTimedMetadataTrackList. Every IVectorView<T *> has the layout of
 * IVectorView<IInspectable *>, so one implementation serves the three of them.
 * A list belongs to its MediaPlaybackItem and shares its reference count.
 */

enum track_list_kind
{
    TRACK_LIST_AUDIO,
    TRACK_LIST_VIDEO,
    TRACK_LIST_TIMED_METADATA,
};

struct track_list
{
    IVectorView_IInspectable IVectorView_IInspectable_iface;
    IIterable_IInspectable IIterable_IInspectable_iface;
    ISingleSelectMediaTrackList ISingleSelectMediaTrackList_iface;
    IMediaPlaybackTimedMetadataTrackList IMediaPlaybackTimedMetadataTrackList_iface;
    IInspectable *outer;

    enum track_list_kind kind;
    const GUID *view_iid;
    const GUID *iterable_iid;
    IInspectable **tracks;
    UINT32 count;
    INT32 selected;

    struct list selected_index_changed_handlers;
    struct list presentation_mode_changed_handlers;
};

static inline struct track_list *impl_from_IVectorView_IInspectable( IVectorView_IInspectable *iface )
{
    return CONTAINING_RECORD( iface, struct track_list, IVectorView_IInspectable_iface );
}

static HRESULT WINAPI track_list_QueryInterface( IVectorView_IInspectable *iface, REFIID iid, void **out )
{
    struct track_list *impl = impl_from_IVectorView_IInspectable( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, impl->view_iid ))
        *out = &impl->IVectorView_IInspectable_iface;
    else if (IsEqualGUID( iid, impl->iterable_iid ))
        *out = &impl->IIterable_IInspectable_iface;
    else if (impl->kind != TRACK_LIST_TIMED_METADATA && IsEqualGUID( iid, &IID_ISingleSelectMediaTrackList ))
        *out = &impl->ISingleSelectMediaTrackList_iface;
    else if (impl->kind == TRACK_LIST_TIMED_METADATA && IsEqualGUID( iid, &IID_IMediaPlaybackTimedMetadataTrackList ))
        *out = &impl->IMediaPlaybackTimedMetadataTrackList_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI track_list_AddRef( IVectorView_IInspectable *iface )
{
    struct track_list *impl = impl_from_IVectorView_IInspectable( iface );
    return IInspectable_AddRef( impl->outer );
}

static ULONG WINAPI track_list_Release( IVectorView_IInspectable *iface )
{
    struct track_list *impl = impl_from_IVectorView_IInspectable( iface );
    return IInspectable_Release( impl->outer );
}

static HRESULT WINAPI track_list_GetIids( IVectorView_IInspectable *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI track_list_GetRuntimeClassName( IVectorView_IInspectable *iface, HSTRING *class_name )
{
    static const WCHAR *names[] =
    {
        RuntimeClass_Windows_Media_Playback_MediaPlaybackAudioTrackList,
        RuntimeClass_Windows_Media_Playback_MediaPlaybackVideoTrackList,
        RuntimeClass_Windows_Media_Playback_MediaPlaybackTimedMetadataTrackList,
    };
    struct track_list *impl = impl_from_IVectorView_IInspectable( iface );
    return WindowsCreateString( names[impl->kind], wcslen( names[impl->kind] ), class_name );
}

static HRESULT WINAPI track_list_GetTrustLevel( IVectorView_IInspectable *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI track_list_GetAt( IVectorView_IInspectable *iface, UINT32 index, IInspectable **value )
{
    struct track_list *impl = impl_from_IVectorView_IInspectable( iface );

    TRACE( "iface %p, index %u, value %p.\n", iface, index, value );

    *value = NULL;
    if (index >= impl->count) return E_BOUNDS;
    IInspectable_AddRef( (*value = impl->tracks[index]) );
    return S_OK;
}

static HRESULT WINAPI track_list_get_Size( IVectorView_IInspectable *iface, UINT32 *value )
{
    struct track_list *impl = impl_from_IVectorView_IInspectable( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->count;
    return S_OK;
}

static HRESULT WINAPI track_list_IndexOf( IVectorView_IInspectable *iface, IInspectable *element, UINT32 *index, BOOLEAN *found )
{
    struct track_list *impl = impl_from_IVectorView_IInspectable( iface );
    UINT32 i;

    TRACE( "iface %p, element %p, index %p, found %p.\n", iface, element, index, found );

    for (i = 0; i < impl->count; i++) if (impl->tracks[i] == element) break;
    *found = i < impl->count;
    *index = *found ? i : 0;
    return S_OK;
}

static HRESULT WINAPI track_list_GetMany( IVectorView_IInspectable *iface, UINT32 start_index, UINT32 items_size,
                                          IInspectable **items, UINT32 *count )
{
    struct track_list *impl = impl_from_IVectorView_IInspectable( iface );
    UINT32 i;

    TRACE( "iface %p, start_index %u, items_size %u, items %p, count %p.\n", iface, start_index, items_size, items, count );

    *count = 0;
    if (start_index > impl->count) return E_BOUNDS;
    for (i = start_index; i < impl->count && *count < items_size; i++)
        IInspectable_AddRef( (items[(*count)++] = impl->tracks[i]) );
    return S_OK;
}

static const struct IVectorView_IInspectableVtbl track_list_vtbl =
{
    track_list_QueryInterface,
    track_list_AddRef,
    track_list_Release,
    /* IInspectable methods */
    track_list_GetIids,
    track_list_GetRuntimeClassName,
    track_list_GetTrustLevel,
    /* IVectorView<IInspectable*> methods */
    track_list_GetAt,
    track_list_get_Size,
    track_list_IndexOf,
    track_list_GetMany,
};

DEFINE_IINSPECTABLE( track_list_iterable, IIterable_IInspectable, struct track_list, IVectorView_IInspectable_iface )

static HRESULT WINAPI track_list_iterable_First( IIterable_IInspectable *iface, IIterator_IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    *value = NULL;
    return E_NOTIMPL;
}

static const struct IIterable_IInspectableVtbl track_list_iterable_vtbl =
{
    track_list_iterable_QueryInterface,
    track_list_iterable_AddRef,
    track_list_iterable_Release,
    /* IInspectable methods */
    track_list_iterable_GetIids,
    track_list_iterable_GetRuntimeClassName,
    track_list_iterable_GetTrustLevel,
    /* IIterable<IInspectable*> methods */
    track_list_iterable_First,
};

DEFINE_IINSPECTABLE( track_list_select, ISingleSelectMediaTrackList, struct track_list, IVectorView_IInspectable_iface )

static HRESULT WINAPI track_list_select_add_SelectedIndexChanged( ISingleSelectMediaTrackList *iface,
        ITypedEventHandler_ISingleSelectMediaTrackList_IInspectable *handler, EventRegistrationToken *token )
{
    struct track_list *impl = impl_from_ISingleSelectMediaTrackList( iface );
    TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );
    return typed_event_handlers_append( &impl->selected_index_changed_handlers, (ITypedEventHandler_IInspectable_IInspectable *)handler, token );
}

static HRESULT WINAPI track_list_select_remove_SelectedIndexChanged( ISingleSelectMediaTrackList *iface, EventRegistrationToken token )
{
    struct track_list *impl = impl_from_ISingleSelectMediaTrackList( iface );
    TRACE( "iface %p, token %#I64x.\n", iface, token.value );
    return typed_event_handlers_remove( &impl->selected_index_changed_handlers, &token );
}

static HRESULT WINAPI track_list_select_put_SelectedIndex( ISingleSelectMediaTrackList *iface, INT32 value )
{
    struct track_list *impl = impl_from_ISingleSelectMediaTrackList( iface );

    TRACE( "iface %p, value %d.\n", iface, value );

    if (value < -1 || value >= (INT32)impl->count) return E_INVALIDARG;
    if (value == impl->selected) return S_OK;
    impl->selected = value;
    if (value >= 0) FIXME( "Track switching is not implemented.\n" );
    typed_event_handlers_notify( &impl->selected_index_changed_handlers, (IInspectable *)iface, NULL );
    return S_OK;
}

static HRESULT WINAPI track_list_select_get_SelectedIndex( ISingleSelectMediaTrackList *iface, INT32 *value )
{
    struct track_list *impl = impl_from_ISingleSelectMediaTrackList( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->selected;
    return S_OK;
}

static const struct ISingleSelectMediaTrackListVtbl track_list_select_vtbl =
{
    /* IUnknown methods */
    track_list_select_QueryInterface,
    track_list_select_AddRef,
    track_list_select_Release,
    /* IInspectable methods */
    track_list_select_GetIids,
    track_list_select_GetRuntimeClassName,
    track_list_select_GetTrustLevel,
    /* ISingleSelectMediaTrackList methods */
    track_list_select_add_SelectedIndexChanged,
    track_list_select_remove_SelectedIndexChanged,
    track_list_select_put_SelectedIndex,
    track_list_select_get_SelectedIndex,
};

DEFINE_IINSPECTABLE( track_list_timed, IMediaPlaybackTimedMetadataTrackList, struct track_list, IVectorView_IInspectable_iface )

static HRESULT WINAPI track_list_timed_add_PresentationModeChanged( IMediaPlaybackTimedMetadataTrackList *iface,
        ITypedEventHandler_MediaPlaybackTimedMetadataTrackList_TimedMetadataPresentationModeChangedEventArgs *handler, EventRegistrationToken *token )
{
    struct track_list *impl = impl_from_IMediaPlaybackTimedMetadataTrackList( iface );
    TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );
    return typed_event_handlers_append( &impl->presentation_mode_changed_handlers, (ITypedEventHandler_IInspectable_IInspectable *)handler, token );
}

static HRESULT WINAPI track_list_timed_remove_PresentationModeChanged( IMediaPlaybackTimedMetadataTrackList *iface, EventRegistrationToken token )
{
    struct track_list *impl = impl_from_IMediaPlaybackTimedMetadataTrackList( iface );
    TRACE( "iface %p, token %#I64x.\n", iface, token.value );
    return typed_event_handlers_remove( &impl->presentation_mode_changed_handlers, &token );
}

static HRESULT WINAPI track_list_timed_GetPresentationMode( IMediaPlaybackTimedMetadataTrackList *iface, UINT32 index,
                                                            TimedMetadataTrackPresentationMode *value )
{
    struct track_list *impl = impl_from_IMediaPlaybackTimedMetadataTrackList( iface );
    TRACE( "iface %p, index %u, value %p.\n", iface, index, value );
    if (index >= impl->count) return E_BOUNDS;
    *value = TimedMetadataTrackPresentationMode_Disabled;
    return S_OK;
}

static HRESULT WINAPI track_list_timed_SetPresentationMode( IMediaPlaybackTimedMetadataTrackList *iface, UINT32 index,
                                                            TimedMetadataTrackPresentationMode value )
{
    struct track_list *impl = impl_from_IMediaPlaybackTimedMetadataTrackList( iface );
    FIXME( "iface %p, index %u, value %d stub!\n", iface, index, value );
    if (index >= impl->count) return E_BOUNDS;
    return S_OK;
}

static const struct IMediaPlaybackTimedMetadataTrackListVtbl track_list_timed_vtbl =
{
    /* IUnknown methods */
    track_list_timed_QueryInterface,
    track_list_timed_AddRef,
    track_list_timed_Release,
    /* IInspectable methods */
    track_list_timed_GetIids,
    track_list_timed_GetRuntimeClassName,
    track_list_timed_GetTrustLevel,
    /* IMediaPlaybackTimedMetadataTrackList methods */
    track_list_timed_add_PresentationModeChanged,
    track_list_timed_remove_PresentationModeChanged,
    track_list_timed_GetPresentationMode,
    track_list_timed_SetPresentationMode,
};

static void track_list_init( struct track_list *list, IInspectable *outer, enum track_list_kind kind )
{
    list->IVectorView_IInspectable_iface.lpVtbl = &track_list_vtbl;
    list->IIterable_IInspectable_iface.lpVtbl = &track_list_iterable_vtbl;
    list->ISingleSelectMediaTrackList_iface.lpVtbl = &track_list_select_vtbl;
    list->IMediaPlaybackTimedMetadataTrackList_iface.lpVtbl = &track_list_timed_vtbl;
    list->outer = outer;
    list->kind = kind;
    list->selected = -1;
    list_init( &list->selected_index_changed_handlers );
    list_init( &list->presentation_mode_changed_handlers );

    switch (kind)
    {
    case TRACK_LIST_AUDIO:
        list->view_iid = &IID_IVectorView_AudioTrack;
        list->iterable_iid = &IID_IIterable_AudioTrack;
        break;
    case TRACK_LIST_VIDEO:
        list->view_iid = &IID_IVectorView_VideoTrack;
        list->iterable_iid = &IID_IIterable_VideoTrack;
        break;
    case TRACK_LIST_TIMED_METADATA:
        list->view_iid = &IID_IVectorView_TimedMetadataTrack;
        list->iterable_iid = &IID_IIterable_TimedMetadataTrack;
        break;
    }
}

static void track_list_cleanup( struct track_list *list )
{
    UINT32 i;
    typed_event_handlers_clear( &list->selected_index_changed_handlers );
    typed_event_handlers_clear( &list->presentation_mode_changed_handlers );
    for (i = 0; i < list->count; i++) IInspectable_Release( list->tracks[i] );
    free( list->tracks );
}

/*
 * Tracks and their encoding properties
 */

struct media_ratio
{
    IMediaRatio IMediaRatio_iface;
    LONG ref;
    UINT32 numerator, denominator;
};

static inline struct media_ratio *impl_from_IMediaRatio( IMediaRatio *iface )
{
    return CONTAINING_RECORD( iface, struct media_ratio, IMediaRatio_iface );
}

static HRESULT WINAPI media_ratio_QueryInterface( IMediaRatio *iface, REFIID iid, void **out )
{
    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaRatio ))
    {
        *out = iface;
        IMediaRatio_AddRef( iface );
        return S_OK;
    }
    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI media_ratio_AddRef( IMediaRatio *iface )
{
    return InterlockedIncrement( &impl_from_IMediaRatio( iface )->ref );
}

static ULONG WINAPI media_ratio_Release( IMediaRatio *iface )
{
    struct media_ratio *impl = impl_from_IMediaRatio( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    if (!ref) free( impl );
    return ref;
}

static HRESULT WINAPI media_ratio_GetIids( IMediaRatio *iface, ULONG *iid_count, IID **iids ) { return E_NOTIMPL; }
static HRESULT WINAPI media_ratio_GetRuntimeClassName( IMediaRatio *iface, HSTRING *class_name ) { return E_NOTIMPL; }
static HRESULT WINAPI media_ratio_GetTrustLevel( IMediaRatio *iface, TrustLevel *trust_level ) { return E_NOTIMPL; }

static HRESULT WINAPI media_ratio_put_Numerator( IMediaRatio *iface, UINT32 value ) { impl_from_IMediaRatio( iface )->numerator = value; return S_OK; }
static HRESULT WINAPI media_ratio_get_Numerator( IMediaRatio *iface, UINT32 *value ) { *value = impl_from_IMediaRatio( iface )->numerator; return S_OK; }
static HRESULT WINAPI media_ratio_put_Denominator( IMediaRatio *iface, UINT32 value ) { impl_from_IMediaRatio( iface )->denominator = value; return S_OK; }
static HRESULT WINAPI media_ratio_get_Denominator( IMediaRatio *iface, UINT32 *value ) { *value = impl_from_IMediaRatio( iface )->denominator; return S_OK; }

static const struct IMediaRatioVtbl media_ratio_vtbl =
{
    /* IUnknown methods */
    media_ratio_QueryInterface,
    media_ratio_AddRef,
    media_ratio_Release,
    /* IInspectable methods */
    media_ratio_GetIids,
    media_ratio_GetRuntimeClassName,
    media_ratio_GetTrustLevel,
    /* IMediaRatio methods */
    media_ratio_put_Numerator,
    media_ratio_get_Numerator,
    media_ratio_put_Denominator,
    media_ratio_get_Denominator,
};

static HRESULT media_ratio_create( UINT32 numerator, UINT32 denominator, IMediaRatio **out )
{
    struct media_ratio *impl;
    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IMediaRatio_iface.lpVtbl = &media_ratio_vtbl;
    impl->ref = 1;
    impl->numerator = numerator;
    impl->denominator = denominator;
    *out = &impl->IMediaRatio_iface;
    return S_OK;
}

/* VideoEncodingProperties and AudioEncodingProperties, as reported for a track. */
struct encoding_properties
{
    IVideoEncodingProperties IVideoEncodingProperties_iface;
    IAudioEncodingProperties IAudioEncodingProperties_iface;
    IMediaEncodingProperties IMediaEncodingProperties_iface;
    LONG ref;
    BOOL video;
    const WCHAR *subtype;
    UINT32 bitrate;
    UINT32 width, height, frame_rate_numerator, frame_rate_denominator;
    UINT32 channels, sample_rate, bits_per_sample;
};

static inline struct encoding_properties *impl_from_IMediaEncodingProperties( IMediaEncodingProperties *iface )
{
    return CONTAINING_RECORD( iface, struct encoding_properties, IMediaEncodingProperties_iface );
}

static HRESULT WINAPI encoding_QueryInterface( IMediaEncodingProperties *iface, REFIID iid, void **out )
{
    struct encoding_properties *impl = impl_from_IMediaEncodingProperties( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ))
        *out = impl->video ? (void *)&impl->IVideoEncodingProperties_iface : (void *)&impl->IAudioEncodingProperties_iface;
    else if (IsEqualGUID( iid, &IID_IMediaEncodingProperties ))
        *out = &impl->IMediaEncodingProperties_iface;
    else if (impl->video && IsEqualGUID( iid, &IID_IVideoEncodingProperties ))
        *out = &impl->IVideoEncodingProperties_iface;
    else if (!impl->video && IsEqualGUID( iid, &IID_IAudioEncodingProperties ))
        *out = &impl->IAudioEncodingProperties_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI encoding_AddRef( IMediaEncodingProperties *iface )
{
    return InterlockedIncrement( &impl_from_IMediaEncodingProperties( iface )->ref );
}

static ULONG WINAPI encoding_Release( IMediaEncodingProperties *iface )
{
    struct encoding_properties *impl = impl_from_IMediaEncodingProperties( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    if (!ref) free( impl );
    return ref;
}

static HRESULT WINAPI encoding_GetIids( IMediaEncodingProperties *iface, ULONG *iid_count, IID **iids ) { return E_NOTIMPL; }

static HRESULT WINAPI encoding_GetRuntimeClassName( IMediaEncodingProperties *iface, HSTRING *class_name )
{
    struct encoding_properties *impl = impl_from_IMediaEncodingProperties( iface );
    const WCHAR *name = impl->video ? RuntimeClass_Windows_Media_MediaProperties_VideoEncodingProperties
                                    : RuntimeClass_Windows_Media_MediaProperties_AudioEncodingProperties;
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI encoding_GetTrustLevel( IMediaEncodingProperties *iface, TrustLevel *trust_level ) { return E_NOTIMPL; }

static HRESULT WINAPI encoding_get_Type( IMediaEncodingProperties *iface, HSTRING *value )
{
    struct encoding_properties *impl = impl_from_IMediaEncodingProperties( iface );
    const WCHAR *type = impl->video ? L"Video" : L"Audio";
    return WindowsCreateString( type, wcslen( type ), value );
}

static HRESULT WINAPI encoding_get_Subtype( IMediaEncodingProperties *iface, HSTRING *value )
{
    struct encoding_properties *impl = impl_from_IMediaEncodingProperties( iface );
    return WindowsCreateString( impl->subtype, wcslen( impl->subtype ), value );
}

static HRESULT WINAPI encoding_put_Subtype( IMediaEncodingProperties *iface, HSTRING value )
{
    FIXME( "iface %p, value %s: read-only properties.\n", iface, debugstr_hstring( value ) );
    return S_OK;
}

static HRESULT WINAPI encoding_get_Properties( IMediaEncodingProperties *iface, IMap_GUID_IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IMediaEncodingPropertiesVtbl encoding_vtbl =
{
    /* IUnknown methods */
    encoding_QueryInterface,
    encoding_AddRef,
    encoding_Release,
    /* IInspectable methods */
    encoding_GetIids,
    encoding_GetRuntimeClassName,
    encoding_GetTrustLevel,
    /* IMediaEncodingProperties methods */
    encoding_get_Properties,
    encoding_get_Type,
    encoding_put_Subtype,
    encoding_get_Subtype,
};

DEFINE_IINSPECTABLE( video_encoding, IVideoEncodingProperties, struct encoding_properties, IMediaEncodingProperties_iface )

static HRESULT WINAPI video_encoding_put_Bitrate( IVideoEncodingProperties *iface, UINT32 value ) { impl_from_IVideoEncodingProperties( iface )->bitrate = value; return S_OK; }
static HRESULT WINAPI video_encoding_get_Bitrate( IVideoEncodingProperties *iface, UINT32 *value ) { *value = impl_from_IVideoEncodingProperties( iface )->bitrate; return S_OK; }
static HRESULT WINAPI video_encoding_put_Width( IVideoEncodingProperties *iface, UINT32 value ) { impl_from_IVideoEncodingProperties( iface )->width = value; return S_OK; }
static HRESULT WINAPI video_encoding_get_Width( IVideoEncodingProperties *iface, UINT32 *value ) { *value = impl_from_IVideoEncodingProperties( iface )->width; return S_OK; }
static HRESULT WINAPI video_encoding_put_Height( IVideoEncodingProperties *iface, UINT32 value ) { impl_from_IVideoEncodingProperties( iface )->height = value; return S_OK; }
static HRESULT WINAPI video_encoding_get_Height( IVideoEncodingProperties *iface, UINT32 *value ) { *value = impl_from_IVideoEncodingProperties( iface )->height; return S_OK; }

static HRESULT WINAPI video_encoding_get_FrameRate( IVideoEncodingProperties *iface, IMediaRatio **value )
{
    struct encoding_properties *impl = impl_from_IVideoEncodingProperties( iface );
    return media_ratio_create( impl->frame_rate_numerator, impl->frame_rate_denominator, value );
}

static HRESULT WINAPI video_encoding_get_PixelAspectRatio( IVideoEncodingProperties *iface, IMediaRatio **value )
{
    return media_ratio_create( 1, 1, value );
}

static const struct IVideoEncodingPropertiesVtbl video_encoding_vtbl =
{
    /* IUnknown methods */
    video_encoding_QueryInterface,
    video_encoding_AddRef,
    video_encoding_Release,
    /* IInspectable methods */
    video_encoding_GetIids,
    video_encoding_GetRuntimeClassName,
    video_encoding_GetTrustLevel,
    /* IVideoEncodingProperties methods */
    video_encoding_put_Bitrate,
    video_encoding_get_Bitrate,
    video_encoding_put_Width,
    video_encoding_get_Width,
    video_encoding_put_Height,
    video_encoding_get_Height,
    video_encoding_get_FrameRate,
    video_encoding_get_PixelAspectRatio,
};

DEFINE_IINSPECTABLE( audio_encoding, IAudioEncodingProperties, struct encoding_properties, IMediaEncodingProperties_iface )

static HRESULT WINAPI audio_encoding_put_Bitrate( IAudioEncodingProperties *iface, UINT32 value ) { impl_from_IAudioEncodingProperties( iface )->bitrate = value; return S_OK; }
static HRESULT WINAPI audio_encoding_get_Bitrate( IAudioEncodingProperties *iface, UINT32 *value ) { *value = impl_from_IAudioEncodingProperties( iface )->bitrate; return S_OK; }
static HRESULT WINAPI audio_encoding_put_ChannelCount( IAudioEncodingProperties *iface, UINT32 value ) { impl_from_IAudioEncodingProperties( iface )->channels = value; return S_OK; }
static HRESULT WINAPI audio_encoding_get_ChannelCount( IAudioEncodingProperties *iface, UINT32 *value ) { *value = impl_from_IAudioEncodingProperties( iface )->channels; return S_OK; }
static HRESULT WINAPI audio_encoding_put_SampleRate( IAudioEncodingProperties *iface, UINT32 value ) { impl_from_IAudioEncodingProperties( iface )->sample_rate = value; return S_OK; }
static HRESULT WINAPI audio_encoding_get_SampleRate( IAudioEncodingProperties *iface, UINT32 *value ) { *value = impl_from_IAudioEncodingProperties( iface )->sample_rate; return S_OK; }
static HRESULT WINAPI audio_encoding_put_BitsPerSample( IAudioEncodingProperties *iface, UINT32 value ) { impl_from_IAudioEncodingProperties( iface )->bits_per_sample = value; return S_OK; }
static HRESULT WINAPI audio_encoding_get_BitsPerSample( IAudioEncodingProperties *iface, UINT32 *value ) { *value = impl_from_IAudioEncodingProperties( iface )->bits_per_sample; return S_OK; }

static const struct IAudioEncodingPropertiesVtbl audio_encoding_vtbl =
{
    /* IUnknown methods */
    audio_encoding_QueryInterface,
    audio_encoding_AddRef,
    audio_encoding_Release,
    /* IInspectable methods */
    audio_encoding_GetIids,
    audio_encoding_GetRuntimeClassName,
    audio_encoding_GetTrustLevel,
    /* IAudioEncodingProperties methods */
    audio_encoding_put_Bitrate,
    audio_encoding_get_Bitrate,
    audio_encoding_put_ChannelCount,
    audio_encoding_get_ChannelCount,
    audio_encoding_put_SampleRate,
    audio_encoding_get_SampleRate,
    audio_encoding_put_BitsPerSample,
    audio_encoding_get_BitsPerSample,
};

static HRESULT encoding_properties_create( BOOL video, const struct presentation_info *info, IInspectable **out )
{
    struct encoding_properties *impl;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IVideoEncodingProperties_iface.lpVtbl = &video_encoding_vtbl;
    impl->IAudioEncodingProperties_iface.lpVtbl = &audio_encoding_vtbl;
    impl->IMediaEncodingProperties_iface.lpVtbl = &encoding_vtbl;
    impl->ref = 1;
    impl->video = video;
    if (video)
    {
        impl->subtype = L"H264";
        impl->bitrate = info->video_bitrate;
        impl->width = info->width;
        impl->height = info->height;
        impl->frame_rate_numerator = info->frame_rate_numerator;
        impl->frame_rate_denominator = info->frame_rate_denominator;
        *out = (IInspectable *)&impl->IVideoEncodingProperties_iface;
    }
    else
    {
        impl->subtype = L"AAC";
        impl->bitrate = info->audio_bitrate;
        impl->channels = info->channels;
        impl->sample_rate = info->sample_rate;
        impl->bits_per_sample = info->bits_per_sample;
        *out = (IInspectable *)&impl->IAudioEncodingProperties_iface;
    }
    return S_OK;
}

/* AudioTrack and VideoTrack */
struct media_track
{
    IMediaTrack IMediaTrack_iface;
    IAudioTrack IAudioTrack_iface;
    IVideoTrack IVideoTrack_iface;
    LONG ref;
    MediaTrackKind kind;
    HSTRING id;
    HSTRING language;
    HSTRING label;
    HSTRING name;
    IInspectable *item;     /* not a reference: the item owns its tracks */
    struct presentation_info info;
};

static inline struct media_track *impl_from_IMediaTrack( IMediaTrack *iface )
{
    return CONTAINING_RECORD( iface, struct media_track, IMediaTrack_iface );
}

static HRESULT WINAPI media_track_QueryInterface( IMediaTrack *iface, REFIID iid, void **out )
{
    struct media_track *impl = impl_from_IMediaTrack( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaTrack ))
        *out = &impl->IMediaTrack_iface;
    else if (impl->kind == MediaTrackKind_Audio && IsEqualGUID( iid, &IID_IAudioTrack ))
        *out = &impl->IAudioTrack_iface;
    else if (impl->kind == MediaTrackKind_Video && IsEqualGUID( iid, &IID_IVideoTrack ))
        *out = &impl->IVideoTrack_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI media_track_AddRef( IMediaTrack *iface )
{
    return InterlockedIncrement( &impl_from_IMediaTrack( iface )->ref );
}

static ULONG WINAPI media_track_Release( IMediaTrack *iface )
{
    struct media_track *impl = impl_from_IMediaTrack( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    if (!ref)
    {
        WindowsDeleteString( impl->id );
        WindowsDeleteString( impl->language );
        WindowsDeleteString( impl->label );
        WindowsDeleteString( impl->name );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI media_track_GetIids( IMediaTrack *iface, ULONG *iid_count, IID **iids ) { return E_NOTIMPL; }

static HRESULT WINAPI media_track_GetRuntimeClassName( IMediaTrack *iface, HSTRING *class_name )
{
    struct media_track *impl = impl_from_IMediaTrack( iface );
    const WCHAR *name = impl->kind == MediaTrackKind_Audio ? RuntimeClass_Windows_Media_Core_AudioTrack
                                                           : RuntimeClass_Windows_Media_Core_VideoTrack;
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI media_track_GetTrustLevel( IMediaTrack *iface, TrustLevel *trust_level ) { return E_NOTIMPL; }

static HRESULT WINAPI media_track_get_Id( IMediaTrack *iface, HSTRING *value ) { return WindowsDuplicateString( impl_from_IMediaTrack( iface )->id, value ); }
static HRESULT WINAPI media_track_get_Language( IMediaTrack *iface, HSTRING *value ) { return WindowsDuplicateString( impl_from_IMediaTrack( iface )->language, value ); }
static HRESULT WINAPI media_track_get_TrackKind( IMediaTrack *iface, MediaTrackKind *value ) { *value = impl_from_IMediaTrack( iface )->kind; return S_OK; }
static HRESULT WINAPI media_track_get_Label( IMediaTrack *iface, HSTRING *value ) { return WindowsDuplicateString( impl_from_IMediaTrack( iface )->label, value ); }

static HRESULT WINAPI media_track_put_Label( IMediaTrack *iface, HSTRING value )
{
    struct media_track *impl = impl_from_IMediaTrack( iface );
    HSTRING copy;
    HRESULT hr;
    if (FAILED(hr = WindowsDuplicateString( value, &copy ))) return hr;
    WindowsDeleteString( impl->label );
    impl->label = copy;
    return S_OK;
}

static const struct IMediaTrackVtbl media_track_vtbl =
{
    /* IUnknown methods */
    media_track_QueryInterface,
    media_track_AddRef,
    media_track_Release,
    /* IInspectable methods */
    media_track_GetIids,
    media_track_GetRuntimeClassName,
    media_track_GetTrustLevel,
    /* IMediaTrack methods */
    media_track_get_Id,
    media_track_get_Language,
    media_track_get_TrackKind,
    media_track_put_Label,
    media_track_get_Label,
};

/* DEFINE_IINSPECTABLE goes at the top level: passed on as a macro argument, the short interface
 * name would expand to its ABI name. */
#define DEFINE_TRACK_KIND( prefix, iface_type, video )                                                     \
    static HRESULT WINAPI prefix##_add_OpenFailed( iface_type *iface, IInspectable *handler, EventRegistrationToken *token ) \
    {                                                                                                      \
        static LONG next_token;                                                                            \
        FIXME( "iface %p, handler %p, token %p: track failures are not reported.\n", iface, handler, token ); \
        token->value = InterlockedIncrement( &next_token );                                                \
        return S_OK;                                                                                       \
    }                                                                                                      \
    static HRESULT WINAPI prefix##_remove_OpenFailed( iface_type *iface, EventRegistrationToken token )    \
    {                                                                                                      \
        return S_OK;                                                                                       \
    }                                                                                                      \
    static HRESULT WINAPI prefix##_GetEncodingProperties( iface_type *iface, IInspectable **value )        \
    {                                                                                                      \
        struct media_track *impl = impl_from_##iface_type( iface );                                        \
        TRACE( "iface %p, value %p.\n", iface, value );                                                    \
        return encoding_properties_create( video, &impl->info, value );                                    \
    }                                                                                                      \
    static HRESULT WINAPI prefix##_get_PlaybackItem( iface_type *iface, IInspectable **value )             \
    {                                                                                                      \
        struct media_track *impl = impl_from_##iface_type( iface );                                        \
        if ((*value = impl->item)) IInspectable_AddRef( *value );                                          \
        return S_OK;                                                                                       \
    }                                                                                                      \
    static HRESULT WINAPI prefix##_get_Name( iface_type *iface, HSTRING *value )                           \
    {                                                                                                      \
        return WindowsDuplicateString( impl_from_##iface_type( iface )->name, value );                     \
    }                                                                                                      \
    static HRESULT WINAPI prefix##_get_SupportInfo( iface_type *iface, IInspectable **value )              \
    {                                                                                                      \
        FIXME( "iface %p, value %p stub!\n", iface, value );                                               \
        *value = NULL;                                                                                     \
        return E_NOTIMPL;                                                                                  \
    }

DEFINE_IINSPECTABLE( audio_track, IAudioTrack, struct media_track, IMediaTrack_iface )
DEFINE_TRACK_KIND( audio_track, IAudioTrack, FALSE )

static const struct IAudioTrackVtbl audio_track_vtbl =
{
    /* IUnknown methods */
    audio_track_QueryInterface,
    audio_track_AddRef,
    audio_track_Release,
    /* IInspectable methods */
    audio_track_GetIids,
    audio_track_GetRuntimeClassName,
    audio_track_GetTrustLevel,
    /* IAudioTrack methods */
    audio_track_add_OpenFailed,
    audio_track_remove_OpenFailed,
    audio_track_GetEncodingProperties,
    audio_track_get_PlaybackItem,
    audio_track_get_Name,
    audio_track_get_SupportInfo,
};

DEFINE_IINSPECTABLE( video_track, IVideoTrack, struct media_track, IMediaTrack_iface )
DEFINE_TRACK_KIND( video_track, IVideoTrack, TRUE )

static const struct IVideoTrackVtbl video_track_vtbl =
{
    /* IUnknown methods */
    video_track_QueryInterface,
    video_track_AddRef,
    video_track_Release,
    /* IInspectable methods */
    video_track_GetIids,
    video_track_GetRuntimeClassName,
    video_track_GetTrustLevel,
    /* IVideoTrack methods */
    video_track_add_OpenFailed,
    video_track_remove_OpenFailed,
    video_track_GetEncodingProperties,
    video_track_get_PlaybackItem,
    video_track_get_Name,
    video_track_get_SupportInfo,
};

static HRESULT media_track_create( MediaTrackKind kind, const struct presentation_info *info, IInspectable *item, IMediaTrack **out )
{
    struct media_track *impl;
    const WCHAR *id = kind == MediaTrackKind_Audio ? L"2" : L"1";

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IMediaTrack_iface.lpVtbl = &media_track_vtbl;
    impl->IAudioTrack_iface.lpVtbl = &audio_track_vtbl;
    impl->IVideoTrack_iface.lpVtbl = &video_track_vtbl;
    impl->ref = 1;
    impl->kind = kind;
    impl->item = item;
    impl->info = *info;
    WindowsCreateString( id, wcslen( id ), &impl->id );
    if (kind == MediaTrackKind_Audio)
    {
        WindowsCreateString( info->audio_language, wcslen( info->audio_language ), &impl->language );
        WindowsCreateString( info->audio_name, wcslen( info->audio_name ), &impl->name );
    }
    *out = &impl->IMediaTrack_iface;
    return S_OK;
}

/* IVectorChangedEventArgs */
struct vector_changed_args
{
    IVectorChangedEventArgs IVectorChangedEventArgs_iface;
    LONG ref;
    CollectionChange change;
    UINT32 index;
};

static inline struct vector_changed_args *impl_from_IVectorChangedEventArgs( IVectorChangedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct vector_changed_args, IVectorChangedEventArgs_iface );
}

static HRESULT WINAPI vector_changed_args_QueryInterface( IVectorChangedEventArgs *iface, REFIID iid, void **out )
{
    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IVectorChangedEventArgs ))
    {
        *out = iface;
        IVectorChangedEventArgs_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI vector_changed_args_AddRef( IVectorChangedEventArgs *iface )
{
    return InterlockedIncrement( &impl_from_IVectorChangedEventArgs( iface )->ref );
}

static ULONG WINAPI vector_changed_args_Release( IVectorChangedEventArgs *iface )
{
    struct vector_changed_args *impl = impl_from_IVectorChangedEventArgs( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    if (!ref) free( impl );
    return ref;
}

static HRESULT WINAPI vector_changed_args_GetIids( IVectorChangedEventArgs *iface, ULONG *iid_count, IID **iids ) { return E_NOTIMPL; }
static HRESULT WINAPI vector_changed_args_GetRuntimeClassName( IVectorChangedEventArgs *iface, HSTRING *class_name ) { return E_NOTIMPL; }
static HRESULT WINAPI vector_changed_args_GetTrustLevel( IVectorChangedEventArgs *iface, TrustLevel *trust_level ) { return E_NOTIMPL; }

static HRESULT WINAPI vector_changed_args_get_CollectionChange( IVectorChangedEventArgs *iface, CollectionChange *value )
{
    *value = impl_from_IVectorChangedEventArgs( iface )->change;
    return S_OK;
}

static HRESULT WINAPI vector_changed_args_get_Index( IVectorChangedEventArgs *iface, UINT32 *value )
{
    *value = impl_from_IVectorChangedEventArgs( iface )->index;
    return S_OK;
}

static const struct IVectorChangedEventArgsVtbl vector_changed_args_vtbl =
{
    vector_changed_args_QueryInterface,
    vector_changed_args_AddRef,
    vector_changed_args_Release,
    /* IInspectable methods */
    vector_changed_args_GetIids,
    vector_changed_args_GetRuntimeClassName,
    vector_changed_args_GetTrustLevel,
    /* IVectorChangedEventArgs methods */
    vector_changed_args_get_CollectionChange,
    vector_changed_args_get_Index,
};

static void notify_track_inserted( struct list *handlers, IInspectable *sender, UINT32 index )
{
    struct vector_changed_args *args;

    if (!(args = calloc( 1, sizeof(*args) ))) return;
    args->IVectorChangedEventArgs_iface.lpVtbl = &vector_changed_args_vtbl;
    args->ref = 1;
    args->change = CollectionChange_ItemInserted;
    args->index = index;
    typed_event_handlers_notify( handlers, sender, (IInspectable *)&args->IVectorChangedEventArgs_iface );
    IVectorChangedEventArgs_Release( &args->IVectorChangedEventArgs_iface );
}

/*
 * MediaPlaybackItem
 */

struct media_playback_item
{
    IMediaPlaybackItem IMediaPlaybackItem_iface;
    IMediaPlaybackSource IMediaPlaybackSource_iface;
    LONG ref;

    IMediaSource2 *source;
    struct track_list audio_tracks;
    struct track_list video_tracks;
    struct track_list timed_metadata_tracks;

    struct list audio_tracks_changed_handlers;
    struct list video_tracks_changed_handlers;
    struct list timed_metadata_tracks_changed_handlers;
};

static inline struct media_playback_item *impl_from_IMediaPlaybackItem( IMediaPlaybackItem *iface )
{
    return CONTAINING_RECORD( iface, struct media_playback_item, IMediaPlaybackItem_iface );
}

static HRESULT WINAPI item_QueryInterface( IMediaPlaybackItem *iface, REFIID iid, void **out )
{
    struct media_playback_item *impl = impl_from_IMediaPlaybackItem( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlaybackItem ))
        *out = &impl->IMediaPlaybackItem_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlaybackSource ))
        *out = &impl->IMediaPlaybackSource_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI item_AddRef( IMediaPlaybackItem *iface )
{
    struct media_playback_item *impl = impl_from_IMediaPlaybackItem( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI item_Release( IMediaPlaybackItem *iface )
{
    struct media_playback_item *impl = impl_from_IMediaPlaybackItem( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );

    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );

    if (!ref)
    {
        typed_event_handlers_clear( &impl->audio_tracks_changed_handlers );
        typed_event_handlers_clear( &impl->video_tracks_changed_handlers );
        typed_event_handlers_clear( &impl->timed_metadata_tracks_changed_handlers );
        track_list_cleanup( &impl->audio_tracks );
        track_list_cleanup( &impl->video_tracks );
        track_list_cleanup( &impl->timed_metadata_tracks );
        IMediaSource2_Release( impl->source );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI item_GetIids( IMediaPlaybackItem *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI item_GetRuntimeClassName( IMediaPlaybackItem *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Playback_MediaPlaybackItem;
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI item_GetTrustLevel( IMediaPlaybackItem *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

#define DEFINE_ITEM_EVENT( name, list )                                                                             \
    static HRESULT WINAPI item_add_##name( IMediaPlaybackItem *iface,                                               \
            ITypedEventHandler_MediaPlaybackItem_IVectorChangedEventArgs *handler, EventRegistrationToken *token )   \
    {                                                                                                               \
        struct media_playback_item *impl = impl_from_IMediaPlaybackItem( iface );                                   \
        TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );                                        \
        return typed_event_handlers_append( &impl->list, (ITypedEventHandler_IInspectable_IInspectable *)handler, token ); \
    }                                                                                                               \
    static HRESULT WINAPI item_remove_##name( IMediaPlaybackItem *iface, EventRegistrationToken token )             \
    {                                                                                                               \
        struct media_playback_item *impl = impl_from_IMediaPlaybackItem( iface );                                   \
        TRACE( "iface %p, token %#I64x.\n", iface, token.value );                                                   \
        return typed_event_handlers_remove( &impl->list, &token );                                                  \
    }

DEFINE_ITEM_EVENT( AudioTracksChanged, audio_tracks_changed_handlers )
DEFINE_ITEM_EVENT( VideoTracksChanged, video_tracks_changed_handlers )
DEFINE_ITEM_EVENT( TimedMetadataTracksChanged, timed_metadata_tracks_changed_handlers )

static HRESULT WINAPI item_get_Source( IMediaPlaybackItem *iface, IMediaSource2 **value )
{
    struct media_playback_item *impl = impl_from_IMediaPlaybackItem( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    IMediaSource2_AddRef( (*value = impl->source) );
    return S_OK;
}

static HRESULT WINAPI item_get_AudioTracks( IMediaPlaybackItem *iface, IVectorView_AudioTrack **value )
{
    struct media_playback_item *impl = impl_from_IMediaPlaybackItem( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = (IVectorView_AudioTrack *)&impl->audio_tracks.IVectorView_IInspectable_iface;
    IVectorView_IInspectable_AddRef( &impl->audio_tracks.IVectorView_IInspectable_iface );
    return S_OK;
}

static HRESULT WINAPI item_get_VideoTracks( IMediaPlaybackItem *iface, IVectorView_VideoTrack **value )
{
    struct media_playback_item *impl = impl_from_IMediaPlaybackItem( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = (IVectorView_VideoTrack *)&impl->video_tracks.IVectorView_IInspectable_iface;
    IVectorView_IInspectable_AddRef( &impl->video_tracks.IVectorView_IInspectable_iface );
    return S_OK;
}

static HRESULT WINAPI item_get_TimedMetadataTracks( IMediaPlaybackItem *iface, IVectorView_TimedMetadataTrack **value )
{
    struct media_playback_item *impl = impl_from_IMediaPlaybackItem( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = (IVectorView_TimedMetadataTrack *)&impl->timed_metadata_tracks.IVectorView_IInspectable_iface;
    IVectorView_IInspectable_AddRef( &impl->timed_metadata_tracks.IVectorView_IInspectable_iface );
    return S_OK;
}

static const struct IMediaPlaybackItemVtbl item_vtbl =
{
    /* IUnknown methods */
    item_QueryInterface,
    item_AddRef,
    item_Release,
    /* IInspectable methods */
    item_GetIids,
    item_GetRuntimeClassName,
    item_GetTrustLevel,
    /* IMediaPlaybackItem methods */
    item_add_AudioTracksChanged,
    item_remove_AudioTracksChanged,
    item_add_VideoTracksChanged,
    item_remove_VideoTracksChanged,
    item_add_TimedMetadataTracksChanged,
    item_remove_TimedMetadataTracksChanged,
    item_get_Source,
    item_get_AudioTracks,
    item_get_VideoTracks,
    item_get_TimedMetadataTracks,
};

DEFINE_IINSPECTABLE( item_playback_source, IMediaPlaybackSource, struct media_playback_item, IMediaPlaybackItem_iface )

static const struct IMediaPlaybackSourceVtbl item_playback_source_vtbl =
{
    /* IUnknown methods */
    item_playback_source_QueryInterface,
    item_playback_source_AddRef,
    item_playback_source_Release,
    /* IInspectable methods */
    item_playback_source_GetIids,
    item_playback_source_GetRuntimeClassName,
    item_playback_source_GetTrustLevel,
    /* IMediaPlaybackSource methods */
};

IMediaSource2 *media_playback_item_get_source( IMediaPlaybackItem *iface )
{
    struct media_playback_item *impl;

    if (!iface || iface->lpVtbl != &item_vtbl) return NULL;
    impl = impl_from_IMediaPlaybackItem( iface );
    IMediaSource2_AddRef( impl->source );
    return impl->source;
}

/* Report the tracks of an opened presentation, as Windows does before MediaOpened. */
void media_playback_item_set_tracks( IMediaPlaybackItem *iface, const struct presentation_info *info )
{
    struct media_playback_item *impl;
    struct track_list *lists[2];
    struct list *handlers[2];
    IMediaTrack *track;
    BOOL present[2];
    UINT i;

    if (!iface || iface->lpVtbl != &item_vtbl) return;
    impl = impl_from_IMediaPlaybackItem( iface );

    lists[0] = &impl->video_tracks;
    handlers[0] = &impl->video_tracks_changed_handlers;
    present[0] = info->has_video;
    lists[1] = &impl->audio_tracks;
    handlers[1] = &impl->audio_tracks_changed_handlers;
    present[1] = info->has_audio;

    for (i = 0; i < 2; i++)
    {
        struct track_list *list = lists[i];
        IInspectable **tracks;

        if (!present[i] || list->count) continue;
        if (FAILED(media_track_create( i ? MediaTrackKind_Audio : MediaTrackKind_Video, info, (IInspectable *)iface, &track ))) continue;
        if (!(tracks = realloc( list->tracks, sizeof(*tracks) )))
        {
            IMediaTrack_Release( track );
            continue;
        }
        list->tracks = tracks;
        list->tracks[0] = (IInspectable *)track;
        list->count = 1;
        list->selected = 0;
        notify_track_inserted( handlers[i], (IInspectable *)iface, 0 );
    }
}

/*
 * Factory
 */

struct media_playback_item_statics
{
    IActivationFactory IActivationFactory_iface;
    IMediaPlaybackItemFactory IMediaPlaybackItemFactory_iface;
    LONG ref;
};

static inline struct media_playback_item_statics *impl_from_IActivationFactory( IActivationFactory *iface )
{
    return CONTAINING_RECORD( iface, struct media_playback_item_statics, IActivationFactory_iface );
}

static HRESULT WINAPI factory_QueryInterface( IActivationFactory *iface, REFIID iid, void **out )
{
    struct media_playback_item_statics *impl = impl_from_IActivationFactory( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IActivationFactory ))
        *out = &impl->IActivationFactory_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlaybackItemFactory ))
        *out = &impl->IMediaPlaybackItemFactory_iface;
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
    struct media_playback_item_statics *impl = impl_from_IActivationFactory( iface );
    return InterlockedIncrement( &impl->ref );
}

static ULONG WINAPI factory_Release( IActivationFactory *iface )
{
    struct media_playback_item_statics *impl = impl_from_IActivationFactory( iface );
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
    FIXME( "iface %p, instance %p: MediaPlaybackItem has no default constructor.\n", iface, instance );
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

DEFINE_IINSPECTABLE( item_factory, IMediaPlaybackItemFactory, struct media_playback_item_statics, IActivationFactory_iface )

static HRESULT WINAPI item_factory_Create( IMediaPlaybackItemFactory *iface, IMediaSource2 *source, IMediaPlaybackItem **value )
{
    struct media_playback_item *impl;

    TRACE( "iface %p, source %p, value %p.\n", iface, source, value );

    *value = NULL;
    if (!source) return E_POINTER;
    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IMediaPlaybackItem_iface.lpVtbl = &item_vtbl;
    impl->IMediaPlaybackSource_iface.lpVtbl = &item_playback_source_vtbl;
    impl->ref = 1;
    IMediaSource2_AddRef( (impl->source = source) );
    track_list_init( &impl->audio_tracks, (IInspectable *)&impl->IMediaPlaybackItem_iface, TRACK_LIST_AUDIO );
    track_list_init( &impl->video_tracks, (IInspectable *)&impl->IMediaPlaybackItem_iface, TRACK_LIST_VIDEO );
    track_list_init( &impl->timed_metadata_tracks, (IInspectable *)&impl->IMediaPlaybackItem_iface, TRACK_LIST_TIMED_METADATA );
    list_init( &impl->audio_tracks_changed_handlers );
    list_init( &impl->video_tracks_changed_handlers );
    list_init( &impl->timed_metadata_tracks_changed_handlers );

    *value = &impl->IMediaPlaybackItem_iface;
    TRACE( "created %p.\n", *value );
    return S_OK;
}

static const struct IMediaPlaybackItemFactoryVtbl item_factory_vtbl =
{
    /* IUnknown methods */
    item_factory_QueryInterface,
    item_factory_AddRef,
    item_factory_Release,
    /* IInspectable methods */
    item_factory_GetIids,
    item_factory_GetRuntimeClassName,
    item_factory_GetTrustLevel,
    /* IMediaPlaybackItemFactory methods */
    item_factory_Create,
};

static struct media_playback_item_statics media_playback_item_statics =
{
    {&factory_vtbl},
    {&item_factory_vtbl},
    1,
};

IActivationFactory *media_playback_item_factory = &media_playback_item_statics.IActivationFactory_iface;
