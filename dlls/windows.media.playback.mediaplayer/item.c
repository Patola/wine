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
