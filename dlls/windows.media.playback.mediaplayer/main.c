/* WinRT Windows.Media.Playback.MediaPlayer Implementation
 *
 * Copyright (C) 2025 Mohamad Al-Jaf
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

#include <math.h>

/* The Media Foundation GUIDs come from mfuuid. */
#include <stdarg.h>
#define COBJMACROS
#include "windef.h"
#include "winbase.h"
#include "mfapi.h"
#include "mferror.h"
#include "mfidl.h"
#include "mfmediaengine.h"
#include "oleauto.h"

#include "initguid.h"
#include "private.h"
#include "robuffer.h"
#include "d3d11.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mediaplayer);

enum player_event
{
    PLAYER_MEDIA_OPENED,
    PLAYER_MEDIA_ENDED,
    PLAYER_MEDIA_FAILED,
    PLAYER_CURRENT_STATE_CHANGED,
    PLAYER_MARKER_REACHED,
    PLAYER_RATE_CHANGED,
    PLAYER_VOLUME_CHANGED,
    PLAYER_SEEK_COMPLETED,
    PLAYER_BUFFERING_STARTED,
    PLAYER_BUFFERING_ENDED,
    PLAYER_IS_MUTED_CHANGED,
    PLAYER_SOURCE_CHANGED,
    PLAYER_VIDEO_FRAME_AVAILABLE,
    PLAYER_EVENT_COUNT
};

enum session_event
{
    SESSION_PLAYBACK_STATE_CHANGED,
    SESSION_PLAYBACK_RATE_CHANGED,
    SESSION_SEEK_COMPLETED,
    SESSION_BUFFERING_STARTED,
    SESSION_BUFFERING_ENDED,
    SESSION_BUFFERING_PROGRESS_CHANGED,
    SESSION_DOWNLOAD_PROGRESS_CHANGED,
    SESSION_NATURAL_DURATION_CHANGED,
    SESSION_POSITION_CHANGED,
    SESSION_NATURAL_VIDEO_SIZE_CHANGED,
    SESSION_BUFFERED_RANGES_CHANGED,
    SESSION_PLAYED_RANGES_CHANGED,
    SESSION_SEEKABLE_RANGES_CHANGED,
    SESSION_SUPPORTED_PLAYBACK_RATES_CHANGED,
    SESSION_EVENT_COUNT
};

enum command_event
{
    COMMAND_PLAY_RECEIVED,
    COMMAND_PAUSE_RECEIVED,
    COMMAND_NEXT_RECEIVED,
    COMMAND_PREVIOUS_RECEIVED,
    COMMAND_FAST_FORWARD_RECEIVED,
    COMMAND_REWIND_RECEIVED,
    COMMAND_SHUFFLE_RECEIVED,
    COMMAND_AUTO_REPEAT_MODE_RECEIVED,
    COMMAND_POSITION_RECEIVED,
    COMMAND_RATE_RECEIVED,
    COMMAND_EVENT_COUNT
};

struct media_player
{
    IMediaPlayer IMediaPlayer_iface;
    IMediaPlayer2 IMediaPlayer2_iface;
    IMediaPlayer3 IMediaPlayer3_iface;
    IMediaPlayer5 IMediaPlayer5_iface;
    IMediaPlayerSource2 IMediaPlayerSource2_iface;
    IClosable IClosable_iface;
    /* The MediaPlaybackSession has its own identity but lives and dies with the player. */
    IMediaPlaybackSession IMediaPlaybackSession_iface;
    IMediaPlaybackSession2 IMediaPlaybackSession2_iface;
    /* Likewise for the MediaPlaybackCommandManager. */
    IMediaPlaybackCommandManager IMediaPlaybackCommandManager_iface;
    LONG ref;

    ISystemMediaTransportControls *controls;
    HWND window;

    CRITICAL_SECTION cs;
    IMediaPlaybackSource *source;
    MediaPlaybackState state;
    boolean auto_play;
    boolean looping;
    boolean muted;
    boolean frame_server;
    boolean real_time;
    boolean mirroring;
    DOUBLE volume;
    DOUBLE rate;
    DOUBLE audio_balance;
    TimeSpan position;
    TimeSpan duration;
    UINT32 video_width, video_height;
    StereoscopicVideoRenderMode stereo_render_mode;
    StereoscopicVideoPackingMode stereo_packing_mode;
    Rect normalized_source_rect;
    MediaPlayerAudioCategory audio_category;
    MediaPlayerAudioDeviceType audio_device_type;

    struct list player_handlers[PLAYER_EVENT_COUNT];
    struct list session_handlers[SESSION_EVENT_COUNT];

    boolean command_manager_enabled;
    struct list command_handlers[COMMAND_EVENT_COUNT];

    /* Playback goes through the Media Foundation media engine, in frame server mode. */
    IMFMediaEngineEx *engine;
    struct engine_notify *notify;
    IMFDXGIDeviceManager *device_manager;   /* the shared one, when the application gave it a device */
    BOOL mf_started;
    LONG generation;                        /* of the source, to drop stale opens */
    BOOL opened;
    BOOL play_requested;
    struct presentation_info info;
    HANDLE frame_stop;
    LONG frame_copy_warned;
};

/* The media engine's IMFMediaEngineNotify. It holds no reference to its player, which detaches
 * it before the engine goes away, so that late events are dropped. */
struct engine_notify
{
    IMFMediaEngineNotify IMFMediaEngineNotify_iface;
    LONG ref;
    SRWLOCK lock;
    struct media_player *player;
};

static inline struct media_player *impl_from_IMediaPlayer( IMediaPlayer *iface )
{
    return CONTAINING_RECORD( iface, struct media_player, IMediaPlayer_iface );
}

static void media_player_notify( struct media_player *impl, enum player_event event, IInspectable *args )
{
    typed_event_handlers_notify( &impl->player_handlers[event], (IInspectable *)&impl->IMediaPlayer_iface, args );
}

static void media_player_notify_session( struct media_player *impl, enum session_event event )
{
    typed_event_handlers_notify( &impl->session_handlers[event], (IInspectable *)&impl->IMediaPlaybackSession_iface, NULL );
}

static void media_player_set_state( struct media_player *impl, MediaPlaybackState state )
{
    EnterCriticalSection( &impl->cs );
    if (impl->state == state)
    {
        LeaveCriticalSection( &impl->cs );
        return;
    }
    impl->state = state;
    LeaveCriticalSection( &impl->cs );

    TRACE( "player %p, state %d.\n", impl, state );
    media_player_notify_session( impl, SESSION_PLAYBACK_STATE_CHANGED );
    media_player_notify( impl, PLAYER_CURRENT_STATE_CHANGED, NULL );
}

/*
 * MediaPlayerFailedEventArgs
 */

struct failed_args
{
    IMediaPlayerFailedEventArgs IMediaPlayerFailedEventArgs_iface;
    LONG ref;
    MediaPlayerError error;
    HRESULT extended_error;
};

static inline struct failed_args *impl_from_IMediaPlayerFailedEventArgs( IMediaPlayerFailedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct failed_args, IMediaPlayerFailedEventArgs_iface );
}

static HRESULT WINAPI failed_args_QueryInterface( IMediaPlayerFailedEventArgs *iface, REFIID iid, void **out )
{
    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlayerFailedEventArgs ))
    {
        *out = iface;
        IMediaPlayerFailedEventArgs_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI failed_args_AddRef( IMediaPlayerFailedEventArgs *iface )
{
    return InterlockedIncrement( &impl_from_IMediaPlayerFailedEventArgs( iface )->ref );
}

static ULONG WINAPI failed_args_Release( IMediaPlayerFailedEventArgs *iface )
{
    struct failed_args *impl = impl_from_IMediaPlayerFailedEventArgs( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    if (!ref) free( impl );
    return ref;
}

static HRESULT WINAPI failed_args_GetIids( IMediaPlayerFailedEventArgs *iface, ULONG *iid_count, IID **iids ) { return E_NOTIMPL; }

static HRESULT WINAPI failed_args_GetRuntimeClassName( IMediaPlayerFailedEventArgs *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Playback_MediaPlayerFailedEventArgs;
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI failed_args_GetTrustLevel( IMediaPlayerFailedEventArgs *iface, TrustLevel *trust_level ) { return E_NOTIMPL; }

static HRESULT WINAPI failed_args_get_Error( IMediaPlayerFailedEventArgs *iface, MediaPlayerError *value )
{
    *value = impl_from_IMediaPlayerFailedEventArgs( iface )->error;
    return S_OK;
}

static HRESULT WINAPI failed_args_get_ExtendedErrorCode( IMediaPlayerFailedEventArgs *iface, HRESULT *value )
{
    *value = impl_from_IMediaPlayerFailedEventArgs( iface )->extended_error;
    return S_OK;
}

static HRESULT WINAPI failed_args_get_ErrorMessage( IMediaPlayerFailedEventArgs *iface, HSTRING *value )
{
    WCHAR buffer[256];
    DWORD len = FormatMessageW( FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL,
                                impl_from_IMediaPlayerFailedEventArgs( iface )->extended_error, 0, buffer, ARRAY_SIZE(buffer), NULL );
    return WindowsCreateString( buffer, len, value );
}

static const struct IMediaPlayerFailedEventArgsVtbl failed_args_vtbl =
{
    /* IUnknown methods */
    failed_args_QueryInterface,
    failed_args_AddRef,
    failed_args_Release,
    /* IInspectable methods */
    failed_args_GetIids,
    failed_args_GetRuntimeClassName,
    failed_args_GetTrustLevel,
    /* IMediaPlayerFailedEventArgs methods */
    failed_args_get_Error,
    failed_args_get_ExtendedErrorCode,
    failed_args_get_ErrorMessage,
};

static void media_player_failed( struct media_player *impl, MediaPlayerError error, HRESULT hr )
{
    struct failed_args *args;

    WARN( "player %p failed, error %d, hr %#lx.\n", impl, error, hr );

    media_player_set_state( impl, MediaPlaybackState_None );
    if (!(args = calloc( 1, sizeof(*args) ))) return;
    args->IMediaPlayerFailedEventArgs_iface.lpVtbl = &failed_args_vtbl;
    args->ref = 1;
    args->error = error;
    args->extended_error = hr;
    media_player_notify( impl, PLAYER_MEDIA_FAILED, (IInspectable *)&args->IMediaPlayerFailedEventArgs_iface );
    IMediaPlayerFailedEventArgs_Release( &args->IMediaPlayerFailedEventArgs_iface );
}

/*
 * The media engine
 */

static IMFMediaEngineEx *media_player_get_engine( struct media_player *impl )
{
    IMFMediaEngineEx *engine;
    EnterCriticalSection( &impl->cs );
    if ((engine = impl->engine)) IMFMediaEngineEx_AddRef( engine );
    LeaveCriticalSection( &impl->cs );
    return engine;
}

static void CALLBACK engine_shutdown_cb( TP_CALLBACK_INSTANCE *instance, void *context )
{
    IMFMediaEngineEx *engine = context;
    IMFMediaEngineEx_Shutdown( engine );
    IMFMediaEngineEx_Release( engine );
}

/* Take the engine away from the player and shut it down on another thread: this can be called
 * from the engine's own event callbacks. */
static void media_player_detach_engine( struct media_player *impl )
{
    struct engine_notify *notify;
    IMFMediaEngineEx *engine;

    EnterCriticalSection( &impl->cs );
    engine = impl->engine;
    notify = impl->notify;
    impl->engine = NULL;
    impl->notify = NULL;
    impl->opened = FALSE;
    LeaveCriticalSection( &impl->cs );

    if (notify)
    {
        AcquireSRWLockExclusive( &notify->lock );
        notify->player = NULL;
        ReleaseSRWLockExclusive( &notify->lock );
        IMFMediaEngineNotify_Release( &notify->IMFMediaEngineNotify_iface );
    }
    if (engine && !TrySubmitThreadpoolCallback( engine_shutdown_cb, engine, NULL ))
        engine_shutdown_cb( NULL, engine );
}

static DWORD CALLBACK frame_thread_proc( void *context )
{
    struct media_player *impl = context;
    LONGLONG pts, last_pts = MINLONGLONG;
    unsigned int repeats = 0;
    HANDLE stop;

    EnterCriticalSection( &impl->cs );
    stop = impl->frame_stop;
    LeaveCriticalSection( &impl->cs );

    SetThreadDescription( GetCurrentThread(), L"wine_mediaplayer_frames" );
    while (WaitForSingleObject( stop, 1 ) == WAIT_TIMEOUT)
    {
        IMFMediaEngineEx *engine;
        BOOL send;

        if (!(engine = media_player_get_engine( impl ))) continue;
        EnterCriticalSection( &impl->cs );
        send = impl->opened && impl->frame_server;
        LeaveCriticalSection( &impl->cs );
        /* The engine can report the same frame again (S_OK, same time): one event per new frame. */
        if (send && IMFMediaEngineEx_OnVideoStreamTick( engine, &pts ) == S_OK)
        {
            if (pts == last_pts) repeats++;
            else
            {
                TRACE( "New frame at %I64d, the previous one was reported %u more times.\n", pts, repeats );
                last_pts = pts;
                repeats = 0;
                media_player_notify( impl, PLAYER_VIDEO_FRAME_AVAILABLE, NULL );
            }
        }
        IMFMediaEngineEx_Release( engine );
    }

    CloseHandle( stop );
    IMediaPlayer_Release( &impl->IMediaPlayer_iface );
    return 0;
}

/* VideoFrameAvailable comes from a thread that watches for new frames, as on Windows. */
static void media_player_start_frames( struct media_player *impl )
{
    HANDLE thread;

    EnterCriticalSection( &impl->cs );
    if (impl->frame_stop)
    {
        LeaveCriticalSection( &impl->cs );
        return;
    }
    impl->frame_stop = CreateEventW( NULL, TRUE, FALSE, NULL );
    LeaveCriticalSection( &impl->cs );

    IMediaPlayer_AddRef( &impl->IMediaPlayer_iface );
    if (!(thread = CreateThread( NULL, 0, frame_thread_proc, impl, 0, NULL )))
    {
        ERR( "Failed to create the frame thread.\n" );
        IMediaPlayer_Release( &impl->IMediaPlayer_iface );
        return;
    }
    CloseHandle( thread );
}

static void media_player_stop_frames( struct media_player *impl )
{
    HANDLE stop;

    EnterCriticalSection( &impl->cs );
    stop = impl->frame_stop;
    impl->frame_stop = NULL;
    LeaveCriticalSection( &impl->cs );
    if (stop) SetEvent( stop );   /* the thread closes it */
}

static void media_player_update_metadata( struct media_player *impl, IMFMediaEngineEx *engine )
{
    DWORD width = 0, height = 0;
    double duration;

    IMFMediaEngineEx_GetNativeVideoSize( engine, &width, &height );
    duration = IMFMediaEngineEx_GetDuration( engine );

    EnterCriticalSection( &impl->cs );
    if (width && height)
    {
        impl->video_width = width;
        impl->video_height = height;
    }
    if (isfinite( duration ) && duration > 0) impl->duration.Duration = duration * 10000000.0;
    LeaveCriticalSection( &impl->cs );
}

static void media_player_on_engine_event( struct media_player *impl, IMFMediaEngineEx *engine, DWORD event, DWORD_PTR param1, DWORD param2 )
{
    IMediaPlaybackItem *item = NULL;
    IMediaPlaybackSource *source;
    BOOL first_open, play;

    TRACE( "player %p, event %lu, param1 %#Ix, param2 %#lx.\n", impl, event, param1, param2 );

    switch (event)
    {
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
        media_player_update_metadata( impl, engine );
        EnterCriticalSection( &impl->cs );
        if ((source = impl->source)) IMediaPlaybackSource_QueryInterface( source, &IID_IMediaPlaybackItem, (void **)&item );
        LeaveCriticalSection( &impl->cs );
        if (item)
        {
            media_playback_item_set_tracks( item, &impl->info );
            IMediaPlaybackItem_Release( item );
        }
        media_player_notify_session( impl, SESSION_NATURAL_VIDEO_SIZE_CHANGED );
        media_player_notify_session( impl, SESSION_NATURAL_DURATION_CHANGED );
        break;

    case MF_MEDIA_ENGINE_EVENT_CANPLAY:
        EnterCriticalSection( &impl->cs );
        first_open = !impl->opened;
        impl->opened = TRUE;
        play = impl->play_requested || impl->auto_play;
        LeaveCriticalSection( &impl->cs );
        if (!first_open) break;
        media_player_update_metadata( impl, engine );
        media_player_set_state( impl, MediaPlaybackState_Paused );
        media_player_notify( impl, PLAYER_MEDIA_OPENED, NULL );
        media_player_start_frames( impl );
        if (play) IMFMediaEngineEx_Play( engine );
        break;

    case MF_MEDIA_ENGINE_EVENT_PLAYING:
        media_player_set_state( impl, MediaPlaybackState_Playing );
        break;

    case MF_MEDIA_ENGINE_EVENT_PAUSE:
        if (impl->opened) media_player_set_state( impl, MediaPlaybackState_Paused );
        break;

    case MF_MEDIA_ENGINE_EVENT_WAITING:
        if (impl->opened) media_player_set_state( impl, MediaPlaybackState_Buffering );
        break;

    case MF_MEDIA_ENGINE_EVENT_SEEKED:
        media_player_notify_session( impl, SESSION_SEEK_COMPLETED );
        media_player_notify( impl, PLAYER_SEEK_COMPLETED, NULL );
        break;

    case MF_MEDIA_ENGINE_EVENT_ENDED:
        media_player_set_state( impl, MediaPlaybackState_Paused );
        media_player_notify( impl, PLAYER_MEDIA_ENDED, NULL );
        break;

    case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
        media_player_update_metadata( impl, engine );
        media_player_notify_session( impl, SESSION_NATURAL_DURATION_CHANGED );
        break;

    case MF_MEDIA_ENGINE_EVENT_FORMATCHANGE:
        media_player_update_metadata( impl, engine );
        media_player_notify_session( impl, SESSION_NATURAL_VIDEO_SIZE_CHANGED );
        break;

    case MF_MEDIA_ENGINE_EVENT_RATECHANGE:
        media_player_notify_session( impl, SESSION_PLAYBACK_RATE_CHANGED );
        break;

    case MF_MEDIA_ENGINE_EVENT_ERROR:
    {
        static const MediaPlayerError errors[] =
        {
            [MF_MEDIA_ENGINE_ERR_ABORTED] = MediaPlayerError_Aborted,
            [MF_MEDIA_ENGINE_ERR_NETWORK] = MediaPlayerError_NetworkError,
            [MF_MEDIA_ENGINE_ERR_DECODE] = MediaPlayerError_DecodingError,
            [MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED] = MediaPlayerError_SourceNotSupported,
            [MF_MEDIA_ENGINE_ERR_ENCRYPTED] = MediaPlayerError_SourceNotSupported,
        };
        media_player_failed( impl, param1 < ARRAY_SIZE(errors) ? errors[param1] : MediaPlayerError_Unknown, param2 );
        break;
    }
    }
}

static inline struct engine_notify *impl_from_IMFMediaEngineNotify( IMFMediaEngineNotify *iface )
{
    return CONTAINING_RECORD( iface, struct engine_notify, IMFMediaEngineNotify_iface );
}

static HRESULT WINAPI engine_notify_QueryInterface( IMFMediaEngineNotify *iface, REFIID riid, void **out )
{
    if (IsEqualIID( riid, &IID_IMFMediaEngineNotify ) || IsEqualIID( riid, &IID_IUnknown ))
    {
        *out = iface;
        IMFMediaEngineNotify_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI engine_notify_AddRef( IMFMediaEngineNotify *iface )
{
    return InterlockedIncrement( &impl_from_IMFMediaEngineNotify( iface )->ref );
}

static ULONG WINAPI engine_notify_Release( IMFMediaEngineNotify *iface )
{
    struct engine_notify *notify = impl_from_IMFMediaEngineNotify( iface );
    ULONG ref = InterlockedDecrement( &notify->ref );
    if (!ref) free( notify );
    return ref;
}

static HRESULT WINAPI engine_notify_EventNotify( IMFMediaEngineNotify *iface, DWORD event, DWORD_PTR param1, DWORD param2 )
{
    struct engine_notify *notify = impl_from_IMFMediaEngineNotify( iface );
    IMFMediaEngineEx *engine = NULL;
    struct media_player *impl;

    AcquireSRWLockShared( &notify->lock );
    if ((impl = notify->player)) IMediaPlayer_AddRef( &impl->IMediaPlayer_iface );
    ReleaseSRWLockShared( &notify->lock );
    if (!impl) return S_OK;

    EnterCriticalSection( &impl->cs );
    if (impl->notify == notify && (engine = impl->engine)) IMFMediaEngineEx_AddRef( engine );
    LeaveCriticalSection( &impl->cs );

    if (engine)
    {
        media_player_on_engine_event( impl, engine, event, param1, param2 );
        IMFMediaEngineEx_Release( engine );
    }
    IMediaPlayer_Release( &impl->IMediaPlayer_iface );
    return S_OK;
}

static const IMFMediaEngineNotifyVtbl engine_notify_vtbl =
{
    engine_notify_QueryInterface,
    engine_notify_AddRef,
    engine_notify_Release,
    engine_notify_EventNotify,
};

/* The shared DXGI device manager, if the application gave it a device (AVPro Video gives it the
 * game's): frames are then converted and copied on the GPU, on the application's device.
 *
 * Each MFLockDXGIDeviceManager call holds one reference, which MFUnlockDXGIDeviceManager drops: the
 * pointer it returns is not released on its own, or every player would take a reference away from
 * the other holders, the application included. */
static IMFDXGIDeviceManager *get_shared_device_manager(void)
{
    IMFDXGIDeviceManager *manager;
    HANDLE handle;
    HRESULT hr;

    if (FAILED(MFLockDXGIDeviceManager( NULL, &manager ))) return NULL;
    if (SUCCEEDED(hr = IMFDXGIDeviceManager_OpenDeviceHandle( manager, &handle )))
        IMFDXGIDeviceManager_CloseDeviceHandle( manager, handle );
    if (FAILED(hr))
    {
        TRACE( "The shared DXGI device manager has no device, hr %#lx.\n", hr );
        MFUnlockDXGIDeviceManager();
        return NULL;
    }
    return manager;
}

static HRESULT media_player_create_engine( struct media_player *impl, IMFMediaEngineEx **out, struct engine_notify **out_notify )
{
    IMFMediaEngineClassFactory *factory = NULL;
    IMFAttributes *attributes = NULL;
    struct engine_notify *notify;
    IMFMediaEngine *engine = NULL;
    HRESULT hr;

    *out = NULL;
    *out_notify = NULL;

    EnterCriticalSection( &impl->cs );
    if (!impl->mf_started && SUCCEEDED(MFStartup( MF_VERSION, MFSTARTUP_FULL ))) impl->mf_started = TRUE;
    if (!impl->device_manager) impl->device_manager = get_shared_device_manager();
    LeaveCriticalSection( &impl->cs );

    if (!(notify = calloc( 1, sizeof(*notify) ))) return E_OUTOFMEMORY;
    notify->IMFMediaEngineNotify_iface.lpVtbl = &engine_notify_vtbl;
    notify->ref = 1;
    InitializeSRWLock( &notify->lock );
    notify->player = impl;

    if (FAILED(hr = CoCreateInstance( &CLSID_MFMediaEngineClassFactory, NULL, CLSCTX_INPROC_SERVER,
                                      &IID_IMFMediaEngineClassFactory, (void **)&factory )))
        goto done;
    if (FAILED(hr = MFCreateAttributes( &attributes, 3 ))) goto done;
    IMFAttributes_SetUnknown( attributes, &MF_MEDIA_ENGINE_CALLBACK, (IUnknown *)&notify->IMFMediaEngineNotify_iface );
    IMFAttributes_SetUINT32( attributes, &MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM );
    if (impl->device_manager) IMFAttributes_SetUnknown( attributes, &MF_MEDIA_ENGINE_DXGI_MANAGER, (IUnknown *)impl->device_manager );
    else FIXME( "No D3D device to play video on: frames can only go to WIC bitmaps.\n" );

    if (FAILED(hr = IMFMediaEngineClassFactory_CreateInstance( factory, impl->real_time ? MF_MEDIA_ENGINE_REAL_TIME_MODE : 0,
                                                               attributes, &engine )))
        goto done;
    if (FAILED(hr = IMFMediaEngine_QueryInterface( engine, &IID_IMFMediaEngineEx, (void **)out ))) goto done;

    IMFMediaEngineEx_SetAutoPlay( *out, FALSE );
    IMFMediaEngineEx_SetLoop( *out, impl->looping );
    IMFMediaEngineEx_SetVolume( *out, impl->volume );
    IMFMediaEngineEx_SetMuted( *out, impl->muted );
    IMFMediaEngineEx_SetDefaultPlaybackRate( *out, impl->rate );
    IMFMediaEngineEx_SetPlaybackRate( *out, impl->rate );

    *out_notify = notify;
    notify = NULL;
    TRACE( "Created media engine %p, device manager %p.\n", *out, impl->device_manager );

done:
    if (FAILED(hr)) ERR( "Failed to create a media engine, hr %#lx.\n", hr );
    if (engine) IMFMediaEngine_Release( engine );
    if (attributes) IMFAttributes_Release( attributes );
    if (factory) IMFMediaEngineClassFactory_Release( factory );
    if (notify)
    {
        notify->player = NULL;
        IMFMediaEngineNotify_Release( &notify->IMFMediaEngineNotify_iface );
    }
    return hr;
}

struct open_params
{
    struct media_player *player;
    IMediaPlaybackSource *source;
    LONG generation;
};

static IAdaptiveMediaSource *get_adaptive_media_source( IMediaPlaybackSource *source );

static void CALLBACK media_player_open_cb( TP_CALLBACK_INSTANCE *instance, void *context )
{
    struct open_params *params = context;
    struct media_player *impl = params->player;
    struct engine_notify *notify = NULL;
    IMFMediaEngineEx *engine = NULL;
    struct presentation_info info;
    IAdaptiveMediaSource *adaptive;
    IMFByteStream *stream = NULL;
    BOOL stale = FALSE;
    HRESULT hr, init;
    BSTR url;

    init = CoInitializeEx( NULL, COINIT_MULTITHREADED );

    if (!(adaptive = get_adaptive_media_source( params->source )))
    {
        FIXME( "Only adaptive streaming sources are supported.\n" );
        media_player_failed( impl, MediaPlayerError_SourceNotSupported, MF_E_UNSUPPORTED_SCHEME );
        goto done;
    }
    hr = adaptive_media_source_create_stream( adaptive, &stream, &info );
    IAdaptiveMediaSource_Release( adaptive );
    if (FAILED(hr))
    {
        media_player_failed( impl, MediaPlayerError_SourceNotSupported, hr );
        goto done;
    }
    if (FAILED(hr = media_player_create_engine( impl, &engine, &notify )))
    {
        media_player_failed( impl, MediaPlayerError_Unknown, hr );
        goto done;
    }

    EnterCriticalSection( &impl->cs );
    if (params->generation != impl->generation) stale = TRUE;
    else
    {
        impl->engine = engine;
        IMFMediaEngineEx_AddRef( engine );
        impl->notify = notify;
        notify = NULL;
        impl->info = info;
        impl->video_width = info.width;
        impl->video_height = info.height;
        impl->duration = info.duration;
    }
    LeaveCriticalSection( &impl->cs );

    if (stale)
    {
        TRACE( "The source changed while opening.\n" );
        goto done;
    }

    url = SysAllocString( L"adaptive.mp4" );
    hr = IMFMediaEngineEx_SetSourceFromByteStream( engine, stream, url );
    SysFreeString( url );
    if (FAILED(hr)) media_player_failed( impl, MediaPlayerError_SourceNotSupported, hr );

done:
    if (notify)
    {
        notify->player = NULL;
        IMFMediaEngineNotify_Release( &notify->IMFMediaEngineNotify_iface );
    }
    if (engine)
    {
        if (stale) IMFMediaEngineEx_Shutdown( engine );
        IMFMediaEngineEx_Release( engine );
    }
    if (stream) IMFByteStream_Release( stream );
    IMediaPlaybackSource_Release( params->source );
    IMediaPlayer_Release( &impl->IMediaPlayer_iface );
    free( params );
    if (SUCCEEDED(init)) CoUninitialize();
}

static HRESULT WINAPI media_player_QueryInterface( IMediaPlayer *iface, REFIID iid, void **out )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlayer ))
        *out = &impl->IMediaPlayer_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlayer2 ))
        *out = &impl->IMediaPlayer2_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlayer3 ))
        *out = &impl->IMediaPlayer3_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlayer5 ))
        *out = &impl->IMediaPlayer5_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlayerSource2 ))
        *out = &impl->IMediaPlayerSource2_iface;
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

static ULONG WINAPI media_player_AddRef( IMediaPlayer *iface )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI media_player_Release( IMediaPlayer *iface )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    UINT i;

    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );

    if (!ref)
    {
        for (i = 0; i < PLAYER_EVENT_COUNT; i++) typed_event_handlers_clear( &impl->player_handlers[i] );
        for (i = 0; i < SESSION_EVENT_COUNT; i++) typed_event_handlers_clear( &impl->session_handlers[i] );
        for (i = 0; i < COMMAND_EVENT_COUNT; i++) typed_event_handlers_clear( &impl->command_handlers[i] );
        media_player_detach_engine( impl );
        if (impl->device_manager) MFUnlockDXGIDeviceManager();
        if (impl->source) IMediaPlaybackSource_Release( impl->source );
        ISystemMediaTransportControls_Release( impl->controls );
        DestroyWindow( impl->window );
        impl->cs.DebugInfo->Spare[0] = 0;
        DeleteCriticalSection( &impl->cs );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI media_player_GetIids( IMediaPlayer *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player_GetRuntimeClassName( IMediaPlayer *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Playback_MediaPlayer;
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI media_player_GetTrustLevel( IMediaPlayer *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

#define DEFINE_PLAYER_PROPERTY( prefix, iface_type, name, type, field, fmt )  \
    static HRESULT WINAPI prefix##_get_##name( iface_type *iface, type *value ) \
    {                                                                         \
        struct media_player *impl = impl_from_##iface_type( iface );          \
        TRACE( "iface %p, value %p.\n", iface, value );                       \
        *value = impl->field;                                                 \
        return S_OK;                                                          \
    }                                                                         \
    static HRESULT WINAPI prefix##_put_##name( iface_type *iface, type value )  \
    {                                                                         \
        struct media_player *impl = impl_from_##iface_type( iface );          \
        TRACE( "iface %p, value " fmt ".\n", iface, value );                  \
        impl->field = value;                                                  \
        return S_OK;                                                          \
    }

DEFINE_PLAYER_PROPERTY( media_player, IMediaPlayer, AutoPlay, boolean, auto_play, "%d" )
static HRESULT WINAPI media_player_get_IsLoopingEnabled( IMediaPlayer *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->looping;
    return S_OK;
}

static HRESULT WINAPI media_player_put_IsLoopingEnabled( IMediaPlayer *iface, boolean value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    TRACE( "iface %p, value %d.\n", iface, value );
    impl->looping = !!value;
    if ((engine = media_player_get_engine( impl )))
    {
        IMFMediaEngineEx_SetLoop( engine, impl->looping );
        IMFMediaEngineEx_Release( engine );
    }
    return S_OK;
}

static HRESULT WINAPI media_player_get_NaturalDuration( IMediaPlayer *iface, TimeSpan *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->duration;
    return S_OK;
}

static HRESULT WINAPI media_player_get_Position( IMediaPlayer *iface, TimeSpan *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    TRACE( "iface %p, value %p.\n", iface, value );
    if ((engine = media_player_get_engine( impl )))
    {
        double time = IMFMediaEngineEx_GetCurrentTime( engine );
        if (isfinite( time ) && time >= 0) impl->position.Duration = time * 10000000.0;
        IMFMediaEngineEx_Release( engine );
    }
    *value = impl->position;
    return S_OK;
}

static HRESULT WINAPI media_player_put_Position( IMediaPlayer *iface, TimeSpan value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;
    TRACE( "iface %p, value %I64d.\n", iface, value.Duration );
    impl->position = value;
    if ((engine = media_player_get_engine( impl )))
    {
        if (FAILED(hr = IMFMediaEngineEx_SetCurrentTime( engine, value.Duration / 1e7 )))
            WARN( "Failed to seek, hr %#lx.\n", hr );
        IMFMediaEngineEx_Release( engine );
    }
    return S_OK;
}

static HRESULT WINAPI media_player_get_BufferingProgress( IMediaPlayer *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->opened ? 1.0 : 0.0;
    return S_OK;
}

static HRESULT WINAPI media_player_get_CurrentState( IMediaPlayer *iface, MediaPlayerState *value )
{
    static const MediaPlayerState states[] =
    {
        [MediaPlaybackState_None] = MediaPlayerState_Closed,
        [MediaPlaybackState_Opening] = MediaPlayerState_Opening,
        [MediaPlaybackState_Buffering] = MediaPlayerState_Buffering,
        [MediaPlaybackState_Playing] = MediaPlayerState_Playing,
        [MediaPlaybackState_Paused] = MediaPlayerState_Paused,
    };
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = states[impl->state];
    return S_OK;
}

static HRESULT WINAPI media_player_get_CanSeek( IMediaPlayer *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->opened && impl->duration.Duration > 0;
    return S_OK;
}

static HRESULT WINAPI media_player_get_CanPause( IMediaPlayer *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = TRUE;
    return S_OK;
}

static HRESULT WINAPI media_player_get_IsProtected( IMediaPlayer *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = FALSE;
    return S_OK;
}

static HRESULT WINAPI media_player_get_IsMuted( IMediaPlayer *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->muted;
    return S_OK;
}

static HRESULT WINAPI media_player_put_IsMuted( IMediaPlayer *iface, boolean value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    TRACE( "iface %p, value %d.\n", iface, value );
    if (impl->muted == !!value) return S_OK;
    impl->muted = !!value;
    if ((engine = media_player_get_engine( impl )))
    {
        IMFMediaEngineEx_SetMuted( engine, impl->muted );
        IMFMediaEngineEx_Release( engine );
    }
    media_player_notify( impl, PLAYER_IS_MUTED_CHANGED, NULL );
    return S_OK;
}

static HRESULT WINAPI media_player_get_PlaybackRate( IMediaPlayer *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->rate;
    return S_OK;
}

static HRESULT WINAPI media_player_put_PlaybackRate( IMediaPlayer *iface, DOUBLE value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    TRACE( "iface %p, value %f.\n", iface, value );
    impl->rate = value;
    if ((engine = media_player_get_engine( impl )))
    {
        IMFMediaEngineEx_SetPlaybackRate( engine, value );
        IMFMediaEngineEx_Release( engine );
    }
    return S_OK;
}

static HRESULT WINAPI media_player_get_Volume( IMediaPlayer *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->volume;
    return S_OK;
}

static HRESULT WINAPI media_player_put_Volume( IMediaPlayer *iface, DOUBLE value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    TRACE( "iface %p, value %f.\n", iface, value );
    if (impl->volume == value) return S_OK;
    impl->volume = value;
    if ((engine = media_player_get_engine( impl )))
    {
        IMFMediaEngineEx_SetVolume( engine, value );
        IMFMediaEngineEx_Release( engine );
    }
    media_player_notify( impl, PLAYER_VOLUME_CHANGED, NULL );
    return S_OK;
}

static HRESULT WINAPI media_player_get_PlaybackMediaMarkers( IMediaPlayer *iface, IPlaybackMediaMarkerSequence **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

#define DEFINE_PLAYER_EVENT( prefix, iface_type, name, handler_type, event )                                         \
    static HRESULT WINAPI prefix##_add_##name( iface_type *iface, handler_type *handler, EventRegistrationToken *token ) \
    {                                                                                                                \
        struct media_player *impl = impl_from_##iface_type( iface );                                                 \
        TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );                                         \
        return typed_event_handlers_append( &impl->player_handlers[event], (ITypedEventHandler_IInspectable_IInspectable *)handler, token ); \
    }                                                                                                                \
    static HRESULT WINAPI prefix##_remove_##name( iface_type *iface, EventRegistrationToken token )                  \
    {                                                                                                                \
        struct media_player *impl = impl_from_##iface_type( iface );                                                 \
        TRACE( "iface %p, token %#I64x.\n", iface, token.value );                                                    \
        return typed_event_handlers_remove( &impl->player_handlers[event], &token );                                 \
    }

DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, MediaOpened, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_MEDIA_OPENED )
DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, MediaEnded, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_MEDIA_ENDED )
DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, MediaFailed, ITypedEventHandler_MediaPlayer_MediaPlayerFailedEventArgs, PLAYER_MEDIA_FAILED )
DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, CurrentStateChanged, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_CURRENT_STATE_CHANGED )
DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, PlaybackMediaMarkerReached, ITypedEventHandler_MediaPlayer_PlaybackMediaMarkerReachedEventArgs,
                     PLAYER_MARKER_REACHED )
DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, MediaPlayerRateChanged, ITypedEventHandler_MediaPlayer_MediaPlayerRateChangedEventArgs,
                     PLAYER_RATE_CHANGED )
DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, VolumeChanged, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_VOLUME_CHANGED )
DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, SeekCompleted, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_SEEK_COMPLETED )
DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, BufferingStarted, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_BUFFERING_STARTED )
DEFINE_PLAYER_EVENT( media_player, IMediaPlayer, BufferingEnded, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_BUFFERING_ENDED )

static HRESULT WINAPI media_player_Play( IMediaPlayer *iface )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    BOOL opened;

    TRACE( "iface %p.\n", iface );

    EnterCriticalSection( &impl->cs );
    impl->play_requested = TRUE;
    opened = impl->opened;
    LeaveCriticalSection( &impl->cs );
    if (opened && (engine = media_player_get_engine( impl )))
    {
        IMFMediaEngineEx_Play( engine );
        IMFMediaEngineEx_Release( engine );
    }
    return S_OK;
}

static HRESULT WINAPI media_player_Pause( IMediaPlayer *iface )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;

    TRACE( "iface %p.\n", iface );

    EnterCriticalSection( &impl->cs );
    impl->play_requested = FALSE;
    LeaveCriticalSection( &impl->cs );
    if ((engine = media_player_get_engine( impl )))
    {
        IMFMediaEngineEx_Pause( engine );
        IMFMediaEngineEx_Release( engine );
    }
    return S_OK;
}

static HRESULT WINAPI media_player_SetUriSource( IMediaPlayer *iface, IUriRuntimeClass *value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IMediaPlayerVtbl media_player_vtbl =
{
    /* IUnknown methods */
    media_player_QueryInterface,
    media_player_AddRef,
    media_player_Release,
    /* IInspectable methods */
    media_player_GetIids,
    media_player_GetRuntimeClassName,
    media_player_GetTrustLevel,
    /* IMediaPlayer methods */
    media_player_get_AutoPlay,
    media_player_put_AutoPlay,
    media_player_get_NaturalDuration,
    media_player_get_Position,
    media_player_put_Position,
    media_player_get_BufferingProgress,
    media_player_get_CurrentState,
    media_player_get_CanSeek,
    media_player_get_CanPause,
    media_player_get_IsLoopingEnabled,
    media_player_put_IsLoopingEnabled,
    media_player_get_IsProtected,
    media_player_get_IsMuted,
    media_player_put_IsMuted,
    media_player_get_PlaybackRate,
    media_player_put_PlaybackRate,
    media_player_get_Volume,
    media_player_put_Volume,
    media_player_get_PlaybackMediaMarkers,
    media_player_add_MediaOpened,
    media_player_remove_MediaOpened,
    media_player_add_MediaEnded,
    media_player_remove_MediaEnded,
    media_player_add_MediaFailed,
    media_player_remove_MediaFailed,
    media_player_add_CurrentStateChanged,
    media_player_remove_CurrentStateChanged,
    media_player_add_PlaybackMediaMarkerReached,
    media_player_remove_PlaybackMediaMarkerReached,
    media_player_add_MediaPlayerRateChanged,
    media_player_remove_MediaPlayerRateChanged,
    media_player_add_VolumeChanged,
    media_player_remove_VolumeChanged,
    media_player_add_SeekCompleted,
    media_player_remove_SeekCompleted,
    media_player_add_BufferingStarted,
    media_player_remove_BufferingStarted,
    media_player_add_BufferingEnded,
    media_player_remove_BufferingEnded,
    media_player_Play,
    media_player_Pause,
    media_player_SetUriSource,
};

DEFINE_IINSPECTABLE( media_player2, IMediaPlayer2, struct media_player, IMediaPlayer_iface )

static HRESULT WINAPI media_player2_get_SystemMediaTransportControls( IMediaPlayer2 *iface, ISystemMediaTransportControls **value )
{
    struct media_player *impl = impl_from_IMediaPlayer2( iface );

    TRACE( "iface %p, value %p\n", iface, value );

    *value = impl->controls;
    ISystemMediaTransportControls_AddRef( *value );
    return S_OK;
}

DEFINE_PLAYER_PROPERTY( media_player2, IMediaPlayer2, AudioCategory, MediaPlayerAudioCategory, audio_category, "%d" )
DEFINE_PLAYER_PROPERTY( media_player2, IMediaPlayer2, AudioDeviceType, MediaPlayerAudioDeviceType, audio_device_type, "%d" )

static const struct IMediaPlayer2Vtbl media_player2_vtbl =
{
    /* IUnknown methods */
    media_player2_QueryInterface,
    media_player2_AddRef,
    media_player2_Release,
    /* IInspectable methods */
    media_player2_GetIids,
    media_player2_GetRuntimeClassName,
    media_player2_GetTrustLevel,
    /* IMediaPlayer2 methods */
    media_player2_get_SystemMediaTransportControls,
    media_player2_get_AudioCategory,
    media_player2_put_AudioCategory,
    media_player2_get_AudioDeviceType,
    media_player2_put_AudioDeviceType,
};

DEFINE_IINSPECTABLE( media_player3, IMediaPlayer3, struct media_player, IMediaPlayer_iface )

DEFINE_PLAYER_EVENT( media_player3, IMediaPlayer3, IsMutedChanged, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_IS_MUTED_CHANGED )
DEFINE_PLAYER_EVENT( media_player3, IMediaPlayer3, SourceChanged, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_SOURCE_CHANGED )
DEFINE_PLAYER_PROPERTY( media_player3, IMediaPlayer3, AudioBalance, DOUBLE, audio_balance, "%f" )
DEFINE_PLAYER_PROPERTY( media_player3, IMediaPlayer3, RealTimePlayback, boolean, real_time, "%d" )
DEFINE_PLAYER_PROPERTY( media_player3, IMediaPlayer3, StereoscopicVideoRenderMode, StereoscopicVideoRenderMode, stereo_render_mode, "%d" )

static HRESULT WINAPI media_player3_get_CommandManager( IMediaPlayer3 *iface, IMediaPlaybackCommandManager **value )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = &impl->IMediaPlaybackCommandManager_iface;
    IMediaPlaybackCommandManager_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI media_player3_get_PlaybackSession( IMediaPlayer3 *iface, IMediaPlaybackSession **value )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = &impl->IMediaPlaybackSession_iface;
    IMediaPlaybackSession_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI media_player3_get_BreakManager( IMediaPlayer3 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_get_AudioDevice( IMediaPlayer3 *iface, IDeviceInformation **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_put_AudioDevice( IMediaPlayer3 *iface, IDeviceInformation *value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_get_TimelineController( IMediaPlayer3 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_put_TimelineController( IMediaPlayer3 *iface, IInspectable *value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_get_TimelineControllerPositionOffset( IMediaPlayer3 *iface, TimeSpan *value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_put_TimelineControllerPositionOffset( IMediaPlayer3 *iface, TimeSpan value )
{
    FIXME( "iface %p, value %I64d stub!\n", iface, value.Duration );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_StepForwardOneFrame( IMediaPlayer3 *iface )
{
    FIXME( "iface %p stub!\n", iface );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_StepBackwardOneFrame( IMediaPlayer3 *iface )
{
    FIXME( "iface %p stub!\n", iface );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_GetAsCastingSource( IMediaPlayer3 *iface, IInspectable **result )
{
    FIXME( "iface %p, result %p stub!\n", iface, result );
    return E_NOTIMPL;
}

static const struct IMediaPlayer3Vtbl media_player3_vtbl =
{
    /* IUnknown methods */
    media_player3_QueryInterface,
    media_player3_AddRef,
    media_player3_Release,
    /* IInspectable methods */
    media_player3_GetIids,
    media_player3_GetRuntimeClassName,
    media_player3_GetTrustLevel,
    /* IMediaPlayer3 methods */
    media_player3_add_IsMutedChanged,
    media_player3_remove_IsMutedChanged,
    media_player3_add_SourceChanged,
    media_player3_remove_SourceChanged,
    media_player3_get_AudioBalance,
    media_player3_put_AudioBalance,
    media_player3_get_RealTimePlayback,
    media_player3_put_RealTimePlayback,
    media_player3_get_StereoscopicVideoRenderMode,
    media_player3_put_StereoscopicVideoRenderMode,
    media_player3_get_BreakManager,
    media_player3_get_CommandManager,
    media_player3_get_AudioDevice,
    media_player3_put_AudioDevice,
    media_player3_get_TimelineController,
    media_player3_put_TimelineController,
    media_player3_get_TimelineControllerPositionOffset,
    media_player3_put_TimelineControllerPositionOffset,
    media_player3_get_PlaybackSession,
    media_player3_StepForwardOneFrame,
    media_player3_StepBackwardOneFrame,
    media_player3_GetAsCastingSource,
};

DEFINE_IINSPECTABLE( media_player5, IMediaPlayer5, struct media_player, IMediaPlayer_iface )

DEFINE_PLAYER_EVENT( media_player5, IMediaPlayer5, VideoFrameAvailable, ITypedEventHandler_MediaPlayer_IInspectable, PLAYER_VIDEO_FRAME_AVAILABLE )

static HRESULT WINAPI media_player5_get_IsVideoFrameServerEnabled( IMediaPlayer5 *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlayer5( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->frame_server;
    return S_OK;
}

static HRESULT WINAPI media_player5_put_IsVideoFrameServerEnabled( IMediaPlayer5 *iface, boolean value )
{
    struct media_player *impl = impl_from_IMediaPlayer5( iface );
    TRACE( "iface %p, value %d.\n", iface, value );
    impl->frame_server = !!value;
    return S_OK;
}

/* IDirect3DDxgiInterfaceAccess (windows.graphics.directx.direct3d11.interop.h) */
typedef struct IDirect3DDxgiInterfaceAccess IDirect3DDxgiInterfaceAccess;
typedef struct
{
    HRESULT (WINAPI *QueryInterface)( IDirect3DDxgiInterfaceAccess *iface, REFIID riid, void **out );
    ULONG (WINAPI *AddRef)( IDirect3DDxgiInterfaceAccess *iface );
    ULONG (WINAPI *Release)( IDirect3DDxgiInterfaceAccess *iface );
    HRESULT (WINAPI *GetInterface)( IDirect3DDxgiInterfaceAccess *iface, REFIID riid, void **out );
} IDirect3DDxgiInterfaceAccessVtbl;
struct IDirect3DDxgiInterfaceAccess { const IDirect3DDxgiInterfaceAccessVtbl *lpVtbl; };
static const GUID IID_IDirect3DDxgiInterfaceAccess = {0xa9b3d012, 0x3df2, 0x4ee3, {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}};

/* Copy the current frame, or part of it, into a surface; the application's frame loop must not
 * see failures for frames that are not there yet. */
static HRESULT media_player_copy_frame( struct media_player *impl, IDirect3DSurface *surface, const MFVideoNormalizedRect *src,
                                        const Rect *target )
{
    MFARGB border = {.rgbBlue = 0, .rgbGreen = 0, .rgbRed = 0, .rgbAlpha = 0xff};
    IDirect3DDxgiInterfaceAccess *access;
    ID3D11Texture2D *texture = NULL;
    D3D11_TEXTURE2D_DESC desc;
    IMFMediaEngineEx *engine;
    HRESULT hr;
    RECT dst;

    if (!surface) return E_POINTER;
    if (!(engine = media_player_get_engine( impl ))) return S_OK;

    if (SUCCEEDED(hr = IDirect3DSurface_QueryInterface( surface, &IID_IDirect3DDxgiInterfaceAccess, (void **)&access )))
    {
        hr = access->lpVtbl->GetInterface( access, &IID_ID3D11Texture2D, (void **)&texture );
        access->lpVtbl->Release( access );
    }
    if (FAILED(hr))
    {
        if (!InterlockedExchange( &impl->frame_copy_warned, 1 ))
            ERR( "Surface %p gives no D3D11 texture, hr %#lx.\n", surface, hr );
        IMFMediaEngineEx_Release( engine );
        return S_OK;
    }

    ID3D11Texture2D_GetDesc( texture, &desc );
    if (target) SetRect( &dst, target->X, target->Y, target->X + target->Width, target->Y + target->Height );
    else SetRect( &dst, 0, 0, desc.Width, desc.Height );

    hr = IMFMediaEngineEx_TransferVideoFrame( engine, (IUnknown *)texture, src, &dst, &border );
    if (FAILED(hr) && !InterlockedExchange( &impl->frame_copy_warned, 1 ))
        WARN( "Failed to transfer a frame to a %ux%u texture of format %#x, hr %#lx.\n", desc.Width, desc.Height, desc.Format, hr );
    TRACE( "Copied a frame to texture %p (%ux%u, format %#x), hr %#lx.\n", texture, desc.Width, desc.Height, desc.Format, hr );

    ID3D11Texture2D_Release( texture );
    IMFMediaEngineEx_Release( engine );
    return S_OK;
}

static HRESULT WINAPI media_player5_CopyFrameToVideoSurface( IMediaPlayer5 *iface, IDirect3DSurface *destination )
{
    struct media_player *impl = impl_from_IMediaPlayer5( iface );
    TRACE( "iface %p, destination %p.\n", iface, destination );
    return media_player_copy_frame( impl, destination, NULL, NULL );
}

static HRESULT WINAPI media_player5_CopyFrameToVideoSurfaceWithTargetRectangle( IMediaPlayer5 *iface, IDirect3DSurface *destination, Rect target_rectangle )
{
    struct media_player *impl = impl_from_IMediaPlayer5( iface );
    TRACE( "iface %p, destination %p, target_rectangle (%f,%f)-(%fx%f).\n", iface, destination, target_rectangle.X,
           target_rectangle.Y, target_rectangle.Width, target_rectangle.Height );
    return media_player_copy_frame( impl, destination, NULL, &target_rectangle );
}

static HRESULT WINAPI media_player5_CopyFrameToStereoscopicVideoSurfaces( IMediaPlayer5 *iface, IDirect3DSurface *left, IDirect3DSurface *right )
{
    static const MFVideoNormalizedRect whole = {0.0f, 0.0f, 1.0f, 1.0f};
    static const MFVideoNormalizedRect top = {0.0f, 0.0f, 1.0f, 0.5f}, bottom = {0.0f, 0.5f, 1.0f, 1.0f};
    static const MFVideoNormalizedRect first = {0.0f, 0.0f, 0.5f, 1.0f}, second = {0.5f, 0.0f, 1.0f, 1.0f};
    struct media_player *impl = impl_from_IMediaPlayer5( iface );
    const MFVideoNormalizedRect *left_src = &whole, *right_src = &whole;

    TRACE( "iface %p, left %p, right %p, packing mode %d.\n", iface, left, right, impl->stereo_packing_mode );

    if (impl->stereo_packing_mode == StereoscopicVideoPackingMode_TopBottom)
    {
        left_src = &top;
        right_src = &bottom;
    }
    else if (impl->stereo_packing_mode == StereoscopicVideoPackingMode_SideBySide)
    {
        left_src = &first;
        right_src = &second;
    }
    media_player_copy_frame( impl, left, left_src, NULL );
    return media_player_copy_frame( impl, right, right_src, NULL );
}

static const struct IMediaPlayer5Vtbl media_player5_vtbl =
{
    /* IUnknown methods */
    media_player5_QueryInterface,
    media_player5_AddRef,
    media_player5_Release,
    /* IInspectable methods */
    media_player5_GetIids,
    media_player5_GetRuntimeClassName,
    media_player5_GetTrustLevel,
    /* IMediaPlayer5 methods */
    media_player5_add_VideoFrameAvailable,
    media_player5_remove_VideoFrameAvailable,
    media_player5_get_IsVideoFrameServerEnabled,
    media_player5_put_IsVideoFrameServerEnabled,
    media_player5_CopyFrameToVideoSurface,
    media_player5_CopyFrameToVideoSurfaceWithTargetRectangle,
    media_player5_CopyFrameToStereoscopicVideoSurfaces,
};

DEFINE_IINSPECTABLE( media_player_source2, IMediaPlayerSource2, struct media_player, IMediaPlayer_iface )

static HRESULT WINAPI media_player_source2_get_Source( IMediaPlayerSource2 *iface, IMediaPlaybackSource **value )
{
    struct media_player *impl = impl_from_IMediaPlayerSource2( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    EnterCriticalSection( &impl->cs );
    if ((*value = impl->source)) IMediaPlaybackSource_AddRef( *value );
    LeaveCriticalSection( &impl->cs );
    return S_OK;
}

/* Find the AdaptiveMediaSource behind a MediaPlaybackItem or a MediaSource. */
static IAdaptiveMediaSource *get_adaptive_media_source( IMediaPlaybackSource *source )
{
    IAdaptiveMediaSource *adaptive = NULL;
    IMediaPlaybackItem *item;
    IMediaSource2 *media_source = NULL;

    if (SUCCEEDED(IMediaPlaybackSource_QueryInterface( source, &IID_IMediaPlaybackItem, (void **)&item )))
    {
        media_source = media_playback_item_get_source( item );
        IMediaPlaybackItem_Release( item );
    }
    else IMediaPlaybackSource_QueryInterface( source, &IID_IMediaSource2, (void **)&media_source );

    if (media_source)
    {
        adaptive = media_source_get_adaptive( media_source );
        IMediaSource2_Release( media_source );
    }
    return adaptive;
}

static HRESULT WINAPI media_player_source2_put_Source( IMediaPlayerSource2 *iface, IMediaPlaybackSource *value )
{
    struct media_player *impl = impl_from_IMediaPlayerSource2( iface );
    struct open_params *params;
    IMediaPlaybackSource *old;
    LONG generation;

    TRACE( "iface %p, value %p.\n", iface, value );

    media_player_detach_engine( impl );

    if (value) IMediaPlaybackSource_AddRef( value );
    EnterCriticalSection( &impl->cs );
    old = impl->source;
    impl->source = value;
    generation = ++impl->generation;
    impl->position.Duration = 0;
    impl->duration.Duration = 0;
    impl->video_width = impl->video_height = 0;
    impl->play_requested = FALSE;
    LeaveCriticalSection( &impl->cs );
    if (old) IMediaPlaybackSource_Release( old );

    media_player_notify( impl, PLAYER_SOURCE_CHANGED, NULL );

    if (!value)
    {
        media_player_set_state( impl, MediaPlaybackState_None );
        return S_OK;
    }

    media_player_set_state( impl, MediaPlaybackState_Opening );

    if (!(params = calloc( 1, sizeof(*params) ))) return E_OUTOFMEMORY;
    params->player = impl;
    params->source = value;
    params->generation = generation;
    IMediaPlayer_AddRef( &impl->IMediaPlayer_iface );
    IMediaPlaybackSource_AddRef( value );
    if (!TrySubmitThreadpoolCallback( media_player_open_cb, params, NULL ))
    {
        IMediaPlaybackSource_Release( value );
        IMediaPlayer_Release( &impl->IMediaPlayer_iface );
        free( params );
        return HRESULT_FROM_WIN32( GetLastError() );
    }
    return S_OK;
}

static const struct IMediaPlayerSource2Vtbl media_player_source2_vtbl =
{
    /* IUnknown methods */
    media_player_source2_QueryInterface,
    media_player_source2_AddRef,
    media_player_source2_Release,
    /* IInspectable methods */
    media_player_source2_GetIids,
    media_player_source2_GetRuntimeClassName,
    media_player_source2_GetTrustLevel,
    /* IMediaPlayerSource2 methods */
    media_player_source2_get_Source,
    media_player_source2_put_Source,
};

DEFINE_IINSPECTABLE( media_player_closable, IClosable, struct media_player, IMediaPlayer_iface )

static HRESULT WINAPI media_player_closable_Close( IClosable *iface )
{
    struct media_player *impl = impl_from_IClosable( iface );
    IMediaPlaybackSource *old;

    TRACE( "iface %p.\n", iface );

    media_player_stop_frames( impl );
    media_player_detach_engine( impl );
    EnterCriticalSection( &impl->cs );
    old = impl->source;
    impl->source = NULL;
    impl->generation++;
    LeaveCriticalSection( &impl->cs );
    if (old) IMediaPlaybackSource_Release( old );
    media_player_set_state( impl, MediaPlaybackState_None );
    return S_OK;
}

static const struct IClosableVtbl media_player_closable_vtbl =
{
    /* IUnknown methods */
    media_player_closable_QueryInterface,
    media_player_closable_AddRef,
    media_player_closable_Release,
    /* IInspectable methods */
    media_player_closable_GetIids,
    media_player_closable_GetRuntimeClassName,
    media_player_closable_GetTrustLevel,
    /* IClosable methods */
    media_player_closable_Close,
};

/*
 * IVectorView<MediaTimeRange>
 */

struct time_range_vector
{
    IVectorView_MediaTimeRange IVectorView_MediaTimeRange_iface;
    LONG ref;
    UINT32 count;
    MediaTimeRange ranges[];
};

static inline struct time_range_vector *impl_from_IVectorView_MediaTimeRange( IVectorView_MediaTimeRange *iface )
{
    return CONTAINING_RECORD( iface, struct time_range_vector, IVectorView_MediaTimeRange_iface );
}

static HRESULT WINAPI time_range_vector_QueryInterface( IVectorView_MediaTimeRange *iface, REFIID iid, void **out )
{
    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IVectorView_MediaTimeRange ))
    {
        IVectorView_MediaTimeRange_AddRef( (*out = iface) );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI time_range_vector_AddRef( IVectorView_MediaTimeRange *iface )
{
    struct time_range_vector *impl = impl_from_IVectorView_MediaTimeRange( iface );
    return InterlockedIncrement( &impl->ref );
}

static ULONG WINAPI time_range_vector_Release( IVectorView_MediaTimeRange *iface )
{
    struct time_range_vector *impl = impl_from_IVectorView_MediaTimeRange( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    if (!ref) free( impl );
    return ref;
}

static HRESULT WINAPI time_range_vector_GetIids( IVectorView_MediaTimeRange *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI time_range_vector_GetRuntimeClassName( IVectorView_MediaTimeRange *iface, HSTRING *class_name )
{
    FIXME( "iface %p, class_name %p stub!\n", iface, class_name );
    return E_NOTIMPL;
}

static HRESULT WINAPI time_range_vector_GetTrustLevel( IVectorView_MediaTimeRange *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI time_range_vector_GetAt( IVectorView_MediaTimeRange *iface, UINT32 index, MediaTimeRange *value )
{
    struct time_range_vector *impl = impl_from_IVectorView_MediaTimeRange( iface );
    TRACE( "iface %p, index %u, value %p.\n", iface, index, value );
    if (index >= impl->count) return E_BOUNDS;
    *value = impl->ranges[index];
    return S_OK;
}

static HRESULT WINAPI time_range_vector_get_Size( IVectorView_MediaTimeRange *iface, UINT32 *value )
{
    struct time_range_vector *impl = impl_from_IVectorView_MediaTimeRange( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->count;
    return S_OK;
}

static HRESULT WINAPI time_range_vector_IndexOf( IVectorView_MediaTimeRange *iface, MediaTimeRange element, UINT32 *index, boolean *found )
{
    struct time_range_vector *impl = impl_from_IVectorView_MediaTimeRange( iface );
    UINT32 i;

    TRACE( "iface %p, element (%I64d-%I64d), index %p, found %p.\n", iface, element.Start.Duration, element.End.Duration, index, found );

    for (i = 0; i < impl->count; i++)
        if (impl->ranges[i].Start.Duration == element.Start.Duration && impl->ranges[i].End.Duration == element.End.Duration) break;
    *found = i < impl->count;
    *index = *found ? i : 0;
    return S_OK;
}

static HRESULT WINAPI time_range_vector_GetMany( IVectorView_MediaTimeRange *iface, UINT32 start_index, UINT32 items_size,
                                                 MediaTimeRange *items, UINT32 *count )
{
    struct time_range_vector *impl = impl_from_IVectorView_MediaTimeRange( iface );
    UINT32 i;

    TRACE( "iface %p, start_index %u, items_size %u, items %p, count %p.\n", iface, start_index, items_size, items, count );

    *count = 0;
    if (start_index > impl->count) return E_BOUNDS;
    for (i = start_index; i < impl->count && *count < items_size; i++) items[(*count)++] = impl->ranges[i];
    return S_OK;
}

static const struct IVectorView_MediaTimeRangeVtbl time_range_vector_vtbl =
{
    time_range_vector_QueryInterface,
    time_range_vector_AddRef,
    time_range_vector_Release,
    /* IInspectable methods */
    time_range_vector_GetIids,
    time_range_vector_GetRuntimeClassName,
    time_range_vector_GetTrustLevel,
    /* IVectorView<MediaTimeRange> methods */
    time_range_vector_GetAt,
    time_range_vector_get_Size,
    time_range_vector_IndexOf,
    time_range_vector_GetMany,
};

static HRESULT time_range_vector_create( const MediaTimeRange *ranges, UINT32 count, IVectorView_MediaTimeRange **out )
{
    struct time_range_vector *impl;

    if (!(impl = calloc( 1, offsetof( struct time_range_vector, ranges[count] ) ))) return E_OUTOFMEMORY;
    impl->IVectorView_MediaTimeRange_iface.lpVtbl = &time_range_vector_vtbl;
    impl->ref = 1;
    impl->count = count;
    if (count) memcpy( impl->ranges, ranges, count * sizeof(*ranges) );
    *out = &impl->IVectorView_MediaTimeRange_iface;
    return S_OK;
}

/*
 * MediaPlaybackSession
 */

static inline struct media_player *impl_from_IMediaPlaybackSession( IMediaPlaybackSession *iface )
{
    return CONTAINING_RECORD( iface, struct media_player, IMediaPlaybackSession_iface );
}

static HRESULT WINAPI session_QueryInterface( IMediaPlaybackSession *iface, REFIID iid, void **out )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlaybackSession ))
        *out = &impl->IMediaPlaybackSession_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlaybackSession2 ))
        *out = &impl->IMediaPlaybackSession2_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI session_AddRef( IMediaPlaybackSession *iface )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return IMediaPlayer_AddRef( &impl->IMediaPlayer_iface );
}

static ULONG WINAPI session_Release( IMediaPlaybackSession *iface )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return IMediaPlayer_Release( &impl->IMediaPlayer_iface );
}

static HRESULT WINAPI session_GetIids( IMediaPlaybackSession *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI session_GetRuntimeClassName( IMediaPlaybackSession *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Playback_MediaPlaybackSession;
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI session_GetTrustLevel( IMediaPlaybackSession *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

#define DEFINE_SESSION_EVENT( prefix, iface_type, name, event )                                                      \
    static HRESULT WINAPI prefix##_add_##name( iface_type *iface, ITypedEventHandler_MediaPlaybackSession_IInspectable *handler, \
                                               EventRegistrationToken *token )                                      \
    {                                                                                                                \
        struct media_player *impl = impl_from_##iface_type( iface );                                                 \
        TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );                                         \
        return typed_event_handlers_append( &impl->session_handlers[event], (ITypedEventHandler_IInspectable_IInspectable *)handler, token ); \
    }                                                                                                                \
    static HRESULT WINAPI prefix##_remove_##name( iface_type *iface, EventRegistrationToken token )                  \
    {                                                                                                                \
        struct media_player *impl = impl_from_##iface_type( iface );                                                 \
        TRACE( "iface %p, token %#I64x.\n", iface, token.value );                                                    \
        return typed_event_handlers_remove( &impl->session_handlers[event], &token );                                \
    }

DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, PlaybackStateChanged, SESSION_PLAYBACK_STATE_CHANGED )
DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, PlaybackRateChanged, SESSION_PLAYBACK_RATE_CHANGED )
DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, SeekCompleted, SESSION_SEEK_COMPLETED )
DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, BufferingStarted, SESSION_BUFFERING_STARTED )
DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, BufferingEnded, SESSION_BUFFERING_ENDED )
DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, BufferingProgressChanged, SESSION_BUFFERING_PROGRESS_CHANGED )
DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, DownloadProgressChanged, SESSION_DOWNLOAD_PROGRESS_CHANGED )
DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, NaturalDurationChanged, SESSION_NATURAL_DURATION_CHANGED )
DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, PositionChanged, SESSION_POSITION_CHANGED )
DEFINE_SESSION_EVENT( session, IMediaPlaybackSession, NaturalVideoSizeChanged, SESSION_NATURAL_VIDEO_SIZE_CHANGED )

static HRESULT WINAPI session_get_MediaPlayer( IMediaPlaybackSession *iface, IMediaPlayer **value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = &impl->IMediaPlayer_iface;
    IMediaPlayer_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI session_get_NaturalDuration( IMediaPlaybackSession *iface, TimeSpan *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_get_NaturalDuration( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_get_Position( IMediaPlaybackSession *iface, TimeSpan *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_get_Position( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_put_Position( IMediaPlaybackSession *iface, TimeSpan value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_put_Position( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_get_PlaybackState( IMediaPlaybackSession *iface, MediaPlaybackState *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->state;
    return S_OK;
}

static HRESULT WINAPI session_get_CanSeek( IMediaPlaybackSession *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_get_CanSeek( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_get_CanPause( IMediaPlaybackSession *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_get_CanPause( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_get_IsProtected( IMediaPlaybackSession *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_get_IsProtected( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_get_PlaybackRate( IMediaPlaybackSession *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_get_PlaybackRate( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_put_PlaybackRate( IMediaPlaybackSession *iface, DOUBLE value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_put_PlaybackRate( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_get_BufferingProgress( IMediaPlaybackSession *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_get_BufferingProgress( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_get_DownloadProgress( IMediaPlaybackSession *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return media_player_get_BufferingProgress( &impl->IMediaPlayer_iface, value );
}

static HRESULT WINAPI session_get_NaturalVideoHeight( IMediaPlaybackSession *iface, UINT32 *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->video_height;
    return S_OK;
}

static HRESULT WINAPI session_get_NaturalVideoWidth( IMediaPlaybackSession *iface, UINT32 *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->video_width;
    return S_OK;
}

static HRESULT WINAPI session_get_NormalizedSourceRect( IMediaPlaybackSession *iface, Rect *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->normalized_source_rect;
    return S_OK;
}

static HRESULT WINAPI session_put_NormalizedSourceRect( IMediaPlaybackSession *iface, Rect value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    FIXME( "iface %p, value (%f,%f)-(%fx%f) semi-stub!\n", iface, value.X, value.Y, value.Width, value.Height );
    impl->normalized_source_rect = value;
    return S_OK;
}

static HRESULT WINAPI session_get_StereoscopicVideoPackingMode( IMediaPlaybackSession *iface, StereoscopicVideoPackingMode *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->stereo_packing_mode;
    return S_OK;
}

static HRESULT WINAPI session_put_StereoscopicVideoPackingMode( IMediaPlaybackSession *iface, StereoscopicVideoPackingMode value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    FIXME( "iface %p, value %d semi-stub!\n", iface, value );
    impl->stereo_packing_mode = value;
    return S_OK;
}

static const struct IMediaPlaybackSessionVtbl session_vtbl =
{
    /* IUnknown methods */
    session_QueryInterface,
    session_AddRef,
    session_Release,
    /* IInspectable methods */
    session_GetIids,
    session_GetRuntimeClassName,
    session_GetTrustLevel,
    /* IMediaPlaybackSession methods */
    session_add_PlaybackStateChanged,
    session_remove_PlaybackStateChanged,
    session_add_PlaybackRateChanged,
    session_remove_PlaybackRateChanged,
    session_add_SeekCompleted,
    session_remove_SeekCompleted,
    session_add_BufferingStarted,
    session_remove_BufferingStarted,
    session_add_BufferingEnded,
    session_remove_BufferingEnded,
    session_add_BufferingProgressChanged,
    session_remove_BufferingProgressChanged,
    session_add_DownloadProgressChanged,
    session_remove_DownloadProgressChanged,
    session_add_NaturalDurationChanged,
    session_remove_NaturalDurationChanged,
    session_add_PositionChanged,
    session_remove_PositionChanged,
    session_add_NaturalVideoSizeChanged,
    session_remove_NaturalVideoSizeChanged,
    session_get_MediaPlayer,
    session_get_NaturalDuration,
    session_get_Position,
    session_put_Position,
    session_get_PlaybackState,
    session_get_CanSeek,
    session_get_CanPause,
    session_get_IsProtected,
    session_get_PlaybackRate,
    session_put_PlaybackRate,
    session_get_BufferingProgress,
    session_get_DownloadProgress,
    session_get_NaturalVideoHeight,
    session_get_NaturalVideoWidth,
    session_get_NormalizedSourceRect,
    session_put_NormalizedSourceRect,
    session_get_StereoscopicVideoPackingMode,
    session_put_StereoscopicVideoPackingMode,
};

DEFINE_IINSPECTABLE( session2, IMediaPlaybackSession2, struct media_player, IMediaPlaybackSession_iface )

DEFINE_SESSION_EVENT( session2, IMediaPlaybackSession2, BufferedRangesChanged, SESSION_BUFFERED_RANGES_CHANGED )
DEFINE_SESSION_EVENT( session2, IMediaPlaybackSession2, PlayedRangesChanged, SESSION_PLAYED_RANGES_CHANGED )
DEFINE_SESSION_EVENT( session2, IMediaPlaybackSession2, SeekableRangesChanged, SESSION_SEEKABLE_RANGES_CHANGED )
DEFINE_SESSION_EVENT( session2, IMediaPlaybackSession2, SupportedPlaybackRatesChanged, SESSION_SUPPORTED_PLAYBACK_RATES_CHANGED )
DEFINE_PLAYER_PROPERTY( session2, IMediaPlaybackSession2, IsMirroring, boolean, mirroring, "%d" )

/* Local presentations are buffered and seekable from start to end once open. */
static HRESULT session_whole_range( struct media_player *impl, IVectorView_MediaTimeRange **value )
{
    MediaTimeRange range = {{0}, impl->duration};
    if (!impl->opened || impl->duration.Duration <= 0) return time_range_vector_create( NULL, 0, value );
    return time_range_vector_create( &range, 1, value );
}

static HRESULT WINAPI session2_GetBufferedRanges( IMediaPlaybackSession2 *iface, IVectorView_MediaTimeRange **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    return session_whole_range( impl_from_IMediaPlaybackSession2( iface ), value );
}

static HRESULT WINAPI session2_GetPlayedRanges( IMediaPlaybackSession2 *iface, IVectorView_MediaTimeRange **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    return time_range_vector_create( NULL, 0, value );
}

static HRESULT WINAPI session2_GetSeekableRanges( IMediaPlaybackSession2 *iface, IVectorView_MediaTimeRange **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    return session_whole_range( impl_from_IMediaPlaybackSession2( iface ), value );
}

static HRESULT WINAPI session2_IsSupportedPlaybackRateRange( IMediaPlaybackSession2 *iface, DOUBLE rate1, DOUBLE rate2, boolean *value )
{
    TRACE( "iface %p, rate1 %f, rate2 %f, value %p.\n", iface, rate1, rate2, value );
    *value = rate1 == 1.0 && rate2 == 1.0;
    return S_OK;
}

static HRESULT WINAPI session2_get_SphericalVideoProjection( IMediaPlaybackSession2 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IMediaPlaybackSession2Vtbl session2_vtbl =
{
    /* IUnknown methods */
    session2_QueryInterface,
    session2_AddRef,
    session2_Release,
    /* IInspectable methods */
    session2_GetIids,
    session2_GetRuntimeClassName,
    session2_GetTrustLevel,
    /* IMediaPlaybackSession2 methods */
    session2_add_BufferedRangesChanged,
    session2_remove_BufferedRangesChanged,
    session2_add_PlayedRangesChanged,
    session2_remove_PlayedRangesChanged,
    session2_add_SeekableRangesChanged,
    session2_remove_SeekableRangesChanged,
    session2_add_SupportedPlaybackRatesChanged,
    session2_remove_SupportedPlaybackRatesChanged,
    session2_get_SphericalVideoProjection,
    session2_get_IsMirroring,
    session2_put_IsMirroring,
    session2_GetBufferedRanges,
    session2_GetPlayedRanges,
    session2_GetSeekableRanges,
    session2_IsSupportedPlaybackRateRange,
};

/*
 * MediaPlaybackCommandManager
 */

static inline struct media_player *impl_from_IMediaPlaybackCommandManager( IMediaPlaybackCommandManager *iface )
{
    return CONTAINING_RECORD( iface, struct media_player, IMediaPlaybackCommandManager_iface );
}

static HRESULT WINAPI command_manager_QueryInterface( IMediaPlaybackCommandManager *iface, REFIID iid, void **out )
{
    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlaybackCommandManager ))
    {
        IMediaPlaybackCommandManager_AddRef( (*out = iface) );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI command_manager_AddRef( IMediaPlaybackCommandManager *iface )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    return IMediaPlayer_AddRef( &impl->IMediaPlayer_iface );
}

static ULONG WINAPI command_manager_Release( IMediaPlaybackCommandManager *iface )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    return IMediaPlayer_Release( &impl->IMediaPlayer_iface );
}

static HRESULT WINAPI command_manager_GetIids( IMediaPlaybackCommandManager *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_GetRuntimeClassName( IMediaPlaybackCommandManager *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Playback_MediaPlaybackCommandManager;
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI command_manager_GetTrustLevel( IMediaPlaybackCommandManager *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_IsEnabled( IMediaPlaybackCommandManager *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->command_manager_enabled;
    return S_OK;
}

static HRESULT WINAPI command_manager_put_IsEnabled( IMediaPlaybackCommandManager *iface, boolean value )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    TRACE( "iface %p, value %d.\n", iface, value );
    impl->command_manager_enabled = !!value;
    return S_OK;
}

static HRESULT WINAPI command_manager_get_MediaPlayer( IMediaPlaybackCommandManager *iface, IMediaPlayer **value )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    IMediaPlayer_AddRef( (*value = &impl->IMediaPlayer_iface) );
    return S_OK;
}

#define DEFINE_COMMAND_EVENT( name, event )                                                                          \
    static HRESULT WINAPI command_manager_add_##name( IMediaPlaybackCommandManager *iface, IInspectable *handler,    \
                                                      EventRegistrationToken *token )                               \
    {                                                                                                                \
        struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );                                 \
        TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );                                         \
        return typed_event_handlers_append( &impl->command_handlers[event], (ITypedEventHandler_IInspectable_IInspectable *)handler, token ); \
    }                                                                                                                \
    static HRESULT WINAPI command_manager_remove_##name( IMediaPlaybackCommandManager *iface, EventRegistrationToken token ) \
    {                                                                                                                \
        struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );                                 \
        TRACE( "iface %p, token %#I64x.\n", iface, token.value );                                                    \
        return typed_event_handlers_remove( &impl->command_handlers[event], &token );                                \
    }

DEFINE_COMMAND_EVENT( PlayReceived, COMMAND_PLAY_RECEIVED )
DEFINE_COMMAND_EVENT( PauseReceived, COMMAND_PAUSE_RECEIVED )
DEFINE_COMMAND_EVENT( NextReceived, COMMAND_NEXT_RECEIVED )
DEFINE_COMMAND_EVENT( PreviousReceived, COMMAND_PREVIOUS_RECEIVED )
DEFINE_COMMAND_EVENT( FastForwardReceived, COMMAND_FAST_FORWARD_RECEIVED )
DEFINE_COMMAND_EVENT( RewindReceived, COMMAND_REWIND_RECEIVED )
DEFINE_COMMAND_EVENT( ShuffleReceived, COMMAND_SHUFFLE_RECEIVED )
DEFINE_COMMAND_EVENT( AutoRepeatModeReceived, COMMAND_AUTO_REPEAT_MODE_RECEIVED )
DEFINE_COMMAND_EVENT( PositionReceived, COMMAND_POSITION_RECEIVED )
DEFINE_COMMAND_EVENT( RateReceived, COMMAND_RATE_RECEIVED )

static HRESULT WINAPI command_manager_get_PlayBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_PauseBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_NextBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_PreviousBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_FastForwardBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_RewindBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_ShuffleBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_AutoRepeatModeBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_PositionBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_RateBehavior( IMediaPlaybackCommandManager *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IMediaPlaybackCommandManagerVtbl command_manager_vtbl =
{
    /* IUnknown methods */
    command_manager_QueryInterface,
    command_manager_AddRef,
    command_manager_Release,
    /* IInspectable methods */
    command_manager_GetIids,
    command_manager_GetRuntimeClassName,
    command_manager_GetTrustLevel,
    /* IMediaPlaybackCommandManager methods */
    command_manager_get_IsEnabled,
    command_manager_put_IsEnabled,
    command_manager_get_MediaPlayer,
    command_manager_get_PlayBehavior,
    command_manager_get_PauseBehavior,
    command_manager_get_NextBehavior,
    command_manager_get_PreviousBehavior,
    command_manager_get_FastForwardBehavior,
    command_manager_get_RewindBehavior,
    command_manager_get_ShuffleBehavior,
    command_manager_get_AutoRepeatModeBehavior,
    command_manager_get_PositionBehavior,
    command_manager_get_RateBehavior,
    command_manager_add_PlayReceived,
    command_manager_remove_PlayReceived,
    command_manager_add_PauseReceived,
    command_manager_remove_PauseReceived,
    command_manager_add_NextReceived,
    command_manager_remove_NextReceived,
    command_manager_add_PreviousReceived,
    command_manager_remove_PreviousReceived,
    command_manager_add_FastForwardReceived,
    command_manager_remove_FastForwardReceived,
    command_manager_add_RewindReceived,
    command_manager_remove_RewindReceived,
    command_manager_add_ShuffleReceived,
    command_manager_remove_ShuffleReceived,
    command_manager_add_AutoRepeatModeReceived,
    command_manager_remove_AutoRepeatModeReceived,
    command_manager_add_PositionReceived,
    command_manager_remove_PositionReceived,
    command_manager_add_RateReceived,
    command_manager_remove_RateReceived,
};

/*
 * Factory
 */

struct media_player_statics
{
    IActivationFactory IActivationFactory_iface;
    LONG ref;
};

static inline struct media_player_statics *impl_from_IActivationFactory( IActivationFactory *iface )
{
    return CONTAINING_RECORD( iface, struct media_player_statics, IActivationFactory_iface );
}

static HRESULT WINAPI factory_QueryInterface( IActivationFactory *iface, REFIID iid, void **out )
{
    struct media_player_statics *impl = impl_from_IActivationFactory( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IActivationFactory ))
    {
        *out = &impl->IActivationFactory_iface;
        IInspectable_AddRef( *out );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI factory_AddRef( IActivationFactory *iface )
{
    struct media_player_statics *impl = impl_from_IActivationFactory( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI factory_Release( IActivationFactory *iface )
{
    struct media_player_statics *impl = impl_from_IActivationFactory( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );
    return ref;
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

static HRESULT get_system_media_transport_controls( HWND *window, ISystemMediaTransportControls **controls )
{
    static const WCHAR *media_control_statics_name = L"Windows.Media.SystemMediaTransportControls";
    ISystemMediaTransportControlsInterop *media_control_interop_statics = NULL;
    IActivationFactory *factory = NULL;
    HSTRING str = NULL;
    HRESULT hr;
    HWND hwnd;

    FIXME( "shell integration not implemented.\n" );

    if (!(hwnd = CreateWindowExW( 0, L"static", NULL, WS_POPUP, 0, 0, 0, 0, NULL, NULL, GetModuleHandleW( NULL ), NULL ))) return HRESULT_FROM_WIN32( GetLastError() );

    if (FAILED(hr = WindowsCreateString( media_control_statics_name, wcslen( media_control_statics_name ), &str ))) goto done;
    if (SUCCEEDED(hr = RoGetActivationFactory( str, &IID_IActivationFactory, (void **)&factory )))
    {
        hr = IActivationFactory_QueryInterface( factory, &IID_ISystemMediaTransportControlsInterop, (void **)&media_control_interop_statics );
        IActivationFactory_Release( factory );
    }
    if (SUCCEEDED(hr))
    {
        hr = ISystemMediaTransportControlsInterop_GetForWindow( media_control_interop_statics, hwnd, &IID_ISystemMediaTransportControls, (void **)controls );
        ISystemMediaTransportControlsInterop_Release( media_control_interop_statics );
    }
    WindowsDeleteString( str );

done:
    if (FAILED(hr)) DestroyWindow( hwnd );
    else *window = hwnd;
    return hr;
}

static HRESULT WINAPI factory_ActivateInstance( IActivationFactory *iface, IInspectable **instance )
{
    struct media_player *impl;
    HRESULT hr;
    UINT i;

    TRACE( "iface %p, instance %p.\n", iface, instance );

    *instance = NULL;

    if (!(impl = calloc( 1, sizeof( *impl ) ))) return E_OUTOFMEMORY;
    if (FAILED(hr = get_system_media_transport_controls( &impl->window, &impl->controls )))
    {
        free( impl );
        return hr;
    }

    impl->IMediaPlayer_iface.lpVtbl = &media_player_vtbl;
    impl->IMediaPlayer2_iface.lpVtbl = &media_player2_vtbl;
    impl->IMediaPlayer3_iface.lpVtbl = &media_player3_vtbl;
    impl->IMediaPlayer5_iface.lpVtbl = &media_player5_vtbl;
    impl->IMediaPlayerSource2_iface.lpVtbl = &media_player_source2_vtbl;
    impl->IClosable_iface.lpVtbl = &media_player_closable_vtbl;
    impl->IMediaPlaybackSession_iface.lpVtbl = &session_vtbl;
    impl->IMediaPlaybackSession2_iface.lpVtbl = &session2_vtbl;
    impl->IMediaPlaybackCommandManager_iface.lpVtbl = &command_manager_vtbl;
    impl->ref = 1;
    impl->auto_play = TRUE;
    impl->volume = 1.0;
    impl->rate = 1.0;
    impl->normalized_source_rect.Width = 1.0;
    impl->normalized_source_rect.Height = 1.0;
    InitializeCriticalSectionEx( &impl->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO );
    impl->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": media_player.cs");
    for (i = 0; i < PLAYER_EVENT_COUNT; i++) list_init( &impl->player_handlers[i] );
    for (i = 0; i < SESSION_EVENT_COUNT; i++) list_init( &impl->session_handlers[i] );
    for (i = 0; i < COMMAND_EVENT_COUNT; i++) list_init( &impl->command_handlers[i] );
    impl->command_manager_enabled = TRUE;

    *instance = (IInspectable *)&impl->IMediaPlayer_iface;
    TRACE( "created %p.\n", *instance );
    return S_OK;
}

static const struct IActivationFactoryVtbl factory_vtbl =
{
    /* IUnknown methods */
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

static struct media_player_statics media_player_statics =
{
    {&factory_vtbl},
    1,
};

static IActivationFactory *media_player_factory = &media_player_statics.IActivationFactory_iface;

HRESULT WINAPI DllGetClassObject( REFCLSID clsid, REFIID riid, void **out )
{
    FIXME( "clsid %s, riid %s, out %p stub!\n", debugstr_guid( clsid ), debugstr_guid( riid ), out );
    return CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllGetActivationFactory( HSTRING classid, IActivationFactory **factory )
{
    const WCHAR *buffer = WindowsGetStringRawBuffer( classid, NULL );

    TRACE( "class %s, factory %p.\n", debugstr_hstring( classid ), factory );

    *factory = NULL;

    if (!wcscmp( buffer, RuntimeClass_Windows_Media_Playback_MediaPlayer ))
        IActivationFactory_QueryInterface( media_player_factory, &IID_IActivationFactory, (void **)factory );
    if (!wcscmp( buffer, RuntimeClass_Windows_Media_Playback_MediaPlaybackItem ))
        IActivationFactory_QueryInterface( media_playback_item_factory, &IID_IActivationFactory, (void **)factory );
    if (!wcscmp( buffer, RuntimeClass_Windows_Media_Core_MediaSource ))
        IActivationFactory_QueryInterface( media_source_factory, &IID_IActivationFactory, (void **)factory );
    if (!wcscmp( buffer, RuntimeClass_Windows_Media_Streaming_Adaptive_AdaptiveMediaSource ))
        IActivationFactory_QueryInterface( adaptive_media_source_factory, &IID_IActivationFactory, (void **)factory );

    if (*factory) return S_OK;
    return CLASS_E_CLASSNOTAVAILABLE;
}
