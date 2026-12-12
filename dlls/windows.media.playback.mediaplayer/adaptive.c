/* WinRT Windows.Media.Streaming.Adaptive.AdaptiveMediaSource Implementation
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
#include "robuffer.h"
#include "bcrypt.h"
#include "mfapi.h"
#include "mfidl.h"
#include "mfreadwrite.h"
#include "mferror.h"
#include "fmp4.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mediaplayer);

/*
 * Helpers: strings and URIs
 */

static WCHAR *wcsdup_n( const WCHAR *str, size_t len )
{
    WCHAR *ret;
    if (!(ret = malloc( (len + 1) * sizeof(WCHAR) ))) return NULL;
    memcpy( ret, str, len * sizeof(WCHAR) );
    ret[len] = 0;
    return ret;
}

static WCHAR *strdupAtoW_utf8( const char *str, size_t len )
{
    int count = MultiByteToWideChar( CP_UTF8, 0, str, len, NULL, 0 );
    WCHAR *ret;
    if (!(ret = malloc( (count + 1) * sizeof(WCHAR) ))) return NULL;
    MultiByteToWideChar( CP_UTF8, 0, str, len, ret, count );
    ret[count] = 0;
    return ret;
}

const char *debugstr_uri( IUriRuntimeClass *uri )
{
    const char *ret;
    HSTRING str;

    if (!uri) return "(null)";
    if (FAILED(IUriRuntimeClass_get_AbsoluteUri( uri, &str ))) return "(error)";
    ret = debugstr_hstring( str );
    WindowsDeleteString( str );
    return ret;
}

HRESULT create_uri( const WCHAR *str, IUriRuntimeClass **uri )
{
    static const WCHAR *name = L"Windows.Foundation.Uri";
    IUriRuntimeClassFactory *factory;
    HSTRING class_str, uri_str;
    HRESULT hr;

    *uri = NULL;
    if (FAILED(hr = WindowsCreateString( name, wcslen( name ), &class_str ))) return hr;
    hr = RoGetActivationFactory( class_str, &IID_IUriRuntimeClassFactory, (void **)&factory );
    WindowsDeleteString( class_str );
    if (FAILED(hr)) return hr;

    if (SUCCEEDED(hr = WindowsCreateString( str, wcslen( str ), &uri_str )))
    {
        hr = IUriRuntimeClassFactory_CreateUri( factory, uri_str, uri );
        WindowsDeleteString( uri_str );
    }
    IUriRuntimeClassFactory_Release( factory );
    return hr;
}

static WCHAR *uri_to_string( IUriRuntimeClass *uri )
{
    const WCHAR *buffer;
    WCHAR *ret = NULL;
    UINT32 len;
    HSTRING str;

    if (FAILED(IUriRuntimeClass_get_AbsoluteUri( uri, &str ))) return NULL;
    buffer = WindowsGetStringRawBuffer( str, &len );
    ret = wcsdup_n( buffer, len );
    WindowsDeleteString( str );
    return ret;
}

/* Resolve a playlist reference (UTF-8) against the URI of the playlist it appears in. */
static WCHAR *resolve_uri( const WCHAR *base, const char *ref, size_t ref_len )
{
    WCHAR *rel, *ret;
    const WCHAR *slash;
    size_t base_len;

    if (!(rel = strdupAtoW_utf8( ref, ref_len ))) return NULL;
    if (wcsstr( rel, L"://" ) || !wcsnicmp( rel, L"data:", 5 )) return rel;

    if (!(slash = wcsrchr( base, '/' ))) slash = wcsrchr( base, '\\' );
    base_len = slash ? slash - base + 1 : 0;
    if (rel[0] == '/' && base_len)
    {
        /* absolute path reference: keep the scheme and authority */
        const WCHAR *path = wcsstr( base, L"://" );
        path = path ? wcschr( path + 3, '/' ) : NULL;
        if (path) base_len = path - base;
    }

    if ((ret = malloc( (base_len + wcslen( rel ) + 1) * sizeof(WCHAR) )))
    {
        memcpy( ret, base, base_len * sizeof(WCHAR) );
        wcscpy( ret + base_len, rel );
    }
    free( rel );
    return ret;
}

static int hex_value( WCHAR c )
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Turn a file: URI (or a plain DOS path) into a DOS path. */
static WCHAR *path_from_uri( const WCHAR *uri )
{
    const WCHAR *src;
    char *utf8, *dst;
    WCHAR *ret, *p;
    size_t len;

    if (!wcsnicmp( uri, L"file:", 5 ))
    {
        src = uri + 5;
        if (src[0] == '/' && src[1] == '/')
        {
            src += 2;
            if (src[0] == '/') src++;                       /* file:///C:/path */
            else if (!wcsnicmp( src, L"localhost/", 10 )) src += 10;
            else src -= 2;                                  /* file://server/share */
        }
    }
    else if (iswalpha( uri[0] ) && uri[1] == ':') src = uri;
    else return NULL;

    /* percent-decode as UTF-8 */
    len = wcslen( src );
    if (!(utf8 = malloc( len * 3 + 1 ))) return NULL;
    for (dst = utf8; *src; src++)
    {
        if (*src == '%' && hex_value( src[1] ) >= 0 && hex_value( src[2] ) >= 0)
        {
            *dst++ = hex_value( src[1] ) * 16 + hex_value( src[2] );
            src += 2;
        }
        else if (*src == '?' || *src == '#') break;
        else dst += WideCharToMultiByte( CP_UTF8, 0, src, 1, dst, 4, NULL, NULL );
    }
    *dst = 0;
    ret = strdupAtoW_utf8( utf8, dst - utf8 );
    free( utf8 );
    if (ret) for (p = ret; *p; p++) if (*p == '/') *p = '\\';
    return ret;
}

static HRESULT read_uri( const WCHAR *uri, BYTE **data, SIZE_T *size )
{
    LARGE_INTEGER file_size;
    HRESULT hr = S_OK;
    WCHAR *path;
    DWORD read;
    HANDLE file;

    *data = NULL;
    *size = 0;

    if (!(path = path_from_uri( uri )))
    {
        FIXME( "Only local files are supported, cannot read %s.\n", debugstr_w( uri ) );
        return E_NOTIMPL;
    }

    file = CreateFileW( path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL );
    if (file == INVALID_HANDLE_VALUE)
    {
        hr = HRESULT_FROM_WIN32( GetLastError() );
        WARN( "Failed to open %s, hr %#lx.\n", debugstr_w( path ), hr );
        free( path );
        return hr;
    }
    free( path );

    if (!GetFileSizeEx( file, &file_size )) hr = HRESULT_FROM_WIN32( GetLastError() );
    else if (!(*data = malloc( file_size.QuadPart + 1 ))) hr = E_OUTOFMEMORY;
    else if (!ReadFile( file, *data, file_size.QuadPart, &read, NULL )) hr = HRESULT_FROM_WIN32( GetLastError() );
    else
    {
        (*data)[read] = 0;
        *size = read;
    }
    CloseHandle( file );

    if (FAILED(hr))
    {
        free( *data );
        *data = NULL;
    }
    return hr;
}

/*
 * HLS playlists (RFC 8216)
 */

struct hls_segment
{
    WCHAR *uri;
    double duration;
};

struct hls_playlist
{
    WCHAR *uri;
    WCHAR *map_uri;
    char key_method[32];
    WCHAR *key_uri;
    BYTE key_iv[16];
    BOOL key_has_iv;
    double target_duration;
    double duration;
    BOOL endlist;
    struct hls_segment *segments;
    UINT segment_count;
};

struct hls_variant
{
    UINT bandwidth;
    UINT width, height;
    char codecs[128];
    char audio_group[64];
    struct hls_playlist playlist;
};

struct hls_audio
{
    char group[64];
    char language[32];
    char name[64];
    BOOL is_default;
    struct hls_playlist playlist;
};

struct hls_manifest
{
    struct hls_variant *variants;
    UINT variant_count;
    struct hls_audio *audios;
    UINT audio_count;
};

static void hls_playlist_cleanup( struct hls_playlist *playlist )
{
    UINT i;
    for (i = 0; i < playlist->segment_count; i++) free( playlist->segments[i].uri );
    free( playlist->segments );
    free( playlist->uri );
    free( playlist->map_uri );
    free( playlist->key_uri );
    memset( playlist, 0, sizeof(*playlist) );
}

static void hls_manifest_cleanup( struct hls_manifest *manifest )
{
    UINT i;
    for (i = 0; i < manifest->variant_count; i++) hls_playlist_cleanup( &manifest->variants[i].playlist );
    for (i = 0; i < manifest->audio_count; i++) hls_playlist_cleanup( &manifest->audios[i].playlist );
    free( manifest->variants );
    free( manifest->audios );
    memset( manifest, 0, sizeof(*manifest) );
}

/* Find NAME=value in an attribute list; quoted values are returned without the quotes. */
static BOOL hls_get_attribute( const char *attrs, const char *name, char *value, size_t size )
{
    size_t name_len = strlen( name );
    const char *p = attrs, *end;
    BOOL quoted = FALSE;

    for (;;)
    {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) return FALSE;
        if (!strncmp( p, name, name_len ) && p[name_len] == '=')
        {
            p += name_len + 1;
            if (*p == '"') { quoted = TRUE; p++; }
            end = p;
            if (quoted) while (*end && *end != '"') end++;
            else while (*end && *end != ',') end++;
            if ((size_t)(end - p) >= size) return FALSE;
            memcpy( value, p, end - p );
            value[end - p] = 0;
            return TRUE;
        }
        /* skip this attribute */
        while (*p && *p != '=' && *p != ',') p++;
        if (*p == '=')
        {
            p++;
            if (*p == '"') { p++; while (*p && *p != '"') p++; if (*p) p++; }
            else while (*p && *p != ',') p++;
        }
    }
}

/* Iterate over the lines of a playlist; LINE is NUL-terminated in a scratch copy. */
static char *hls_next_line( char **cursor )
{
    char *line = *cursor, *end;
    if (!line || !*line) return NULL;
    end = line + strcspn( line, "\r\n" );
    *cursor = end + strspn( end, "\r\n" );
    *end = 0;
    return line;
}

static HRESULT hls_parse_media_playlist( struct hls_playlist *playlist, char *text )
{
    double next_duration = 0;
    char value[512], *line, *cursor = text;
    UINT capacity = 0;

    while ((line = hls_next_line( &cursor )))
    {
        if (!strncmp( line, "#EXTINF:", 8 )) next_duration = atof( line + 8 );
        else if (!strncmp( line, "#EXT-X-TARGETDURATION:", 22 )) playlist->target_duration = atof( line + 22 );
        else if (!strncmp( line, "#EXT-X-ENDLIST", 14 )) playlist->endlist = TRUE;
        else if (!strncmp( line, "#EXT-X-MAP:", 11 ))
        {
            if (hls_get_attribute( line + 11, "URI", value, sizeof(value) ))
            {
                free( playlist->map_uri );
                playlist->map_uri = resolve_uri( playlist->uri, value, strlen( value ) );
            }
            if (hls_get_attribute( line + 11, "BYTERANGE", value, sizeof(value) ))
                FIXME( "EXT-X-MAP byte ranges are not supported.\n" );
        }
        else if (!strncmp( line, "#EXT-X-KEY:", 11 ))
        {
            hls_get_attribute( line + 11, "METHOD", playlist->key_method, sizeof(playlist->key_method) );
            free( playlist->key_uri );
            playlist->key_uri = NULL;
            if (hls_get_attribute( line + 11, "URI", value, sizeof(value) ))
                playlist->key_uri = resolve_uri( playlist->uri, value, strlen( value ) );
            playlist->key_has_iv = FALSE;
            if (hls_get_attribute( line + 11, "IV", value, sizeof(value) ) && (value[1] == 'x' || value[1] == 'X'))
            {
                const char *hex = value + 2;
                size_t i, len = strlen( hex );
                memset( playlist->key_iv, 0, sizeof(playlist->key_iv) );
                for (i = 0; i < 32 && i < len; i++)
                {
                    int v = hex_value( hex[len - 1 - i] );
                    if (v < 0) break;
                    playlist->key_iv[15 - i / 2] |= (i % 2) ? v << 4 : v;
                }
                playlist->key_has_iv = TRUE;
            }
        }
        else if (!strncmp( line, "#EXT-X-BYTERANGE", 16 )) FIXME( "Segment byte ranges are not supported.\n" );
        else if (line[0] && line[0] != '#')
        {
            if (playlist->segment_count == capacity)
            {
                struct hls_segment *segments;
                capacity = max( 16, capacity * 2 );
                if (!(segments = realloc( playlist->segments, capacity * sizeof(*segments) ))) return E_OUTOFMEMORY;
                playlist->segments = segments;
            }
            playlist->segments[playlist->segment_count].uri = resolve_uri( playlist->uri, line, strlen( line ) );
            playlist->segments[playlist->segment_count].duration = next_duration;
            playlist->duration += next_duration;
            playlist->segment_count++;
            next_duration = 0;
        }
    }

    return playlist->segment_count ? S_OK : E_FAIL;
}

static HRESULT hls_load_media_playlist( struct hls_playlist *playlist )
{
    SIZE_T size;
    BYTE *data;
    HRESULT hr;

    if (FAILED(hr = read_uri( playlist->uri, &data, &size ))) return hr;
    hr = hls_parse_media_playlist( playlist, (char *)data );
    free( data );

    TRACE( "%s: %u segments, %.3f s, map %s, key %s %s, endlist %d.\n", debugstr_w( playlist->uri ),
           playlist->segment_count, playlist->duration, debugstr_w( playlist->map_uri ), debugstr_a( playlist->key_method ),
           debugstr_w( playlist->key_uri ), playlist->endlist );
    return hr;
}

static HRESULT hls_parse_manifest( struct hls_manifest *manifest, const WCHAR *uri, char *text )
{
    char value[512], *line, *cursor = text;
    struct hls_variant *pending = NULL;
    UINT i;

    if (strncmp( text, "#EXTM3U", 7 )) return E_FAIL;

    if (strstr( text, "#EXTINF:" ))
    {
        /* a media playlist used directly as the manifest */
        if (!(manifest->variants = calloc( 1, sizeof(*manifest->variants) ))) return E_OUTOFMEMORY;
        manifest->variant_count = 1;
        manifest->variants[0].playlist.uri = wcsdup_n( uri, wcslen( uri ) );
        return hls_parse_media_playlist( &manifest->variants[0].playlist, text );
    }

    while ((line = hls_next_line( &cursor )))
    {
        if (!strncmp( line, "#EXT-X-STREAM-INF:", 18 ))
        {
            struct hls_variant *variants = realloc( manifest->variants, (manifest->variant_count + 1) * sizeof(*variants) );
            if (!variants) return E_OUTOFMEMORY;
            manifest->variants = variants;
            pending = &variants[manifest->variant_count];
            memset( pending, 0, sizeof(*pending) );
            if (hls_get_attribute( line + 18, "BANDWIDTH", value, sizeof(value) )) pending->bandwidth = atoi( value );
            if (hls_get_attribute( line + 18, "RESOLUTION", value, sizeof(value) )) sscanf( value, "%ux%u", &pending->width, &pending->height );
            hls_get_attribute( line + 18, "CODECS", pending->codecs, sizeof(pending->codecs) );
            hls_get_attribute( line + 18, "AUDIO", pending->audio_group, sizeof(pending->audio_group) );
        }
        else if (!strncmp( line, "#EXT-X-MEDIA:", 13 ))
        {
            struct hls_audio *audios, *audio;
            if (!hls_get_attribute( line + 13, "TYPE", value, sizeof(value) ) || strcmp( value, "AUDIO" )) continue;
            if (!hls_get_attribute( line + 13, "URI", value, sizeof(value) )) continue; /* muxed into the variant */
            if (!(audios = realloc( manifest->audios, (manifest->audio_count + 1) * sizeof(*audios) ))) return E_OUTOFMEMORY;
            manifest->audios = audios;
            audio = &audios[manifest->audio_count++];
            memset( audio, 0, sizeof(*audio) );
            audio->playlist.uri = resolve_uri( uri, value, strlen( value ) );
            hls_get_attribute( line + 13, "GROUP-ID", audio->group, sizeof(audio->group) );
            hls_get_attribute( line + 13, "LANGUAGE", audio->language, sizeof(audio->language) );
            hls_get_attribute( line + 13, "NAME", audio->name, sizeof(audio->name) );
            audio->is_default = hls_get_attribute( line + 13, "DEFAULT", value, sizeof(value) ) && !strcmp( value, "YES" );
        }
        else if (line[0] && line[0] != '#' && pending)
        {
            pending->playlist.uri = resolve_uri( uri, line, strlen( line ) );
            manifest->variant_count++;
            pending = NULL;
        }
    }

    if (!manifest->variant_count) return E_FAIL;

    for (i = 0; i < manifest->variant_count; i++)
        TRACE( "variant %u: bandwidth %u, %ux%u, codecs %s, audio %s, %s.\n", i, manifest->variants[i].bandwidth,
               manifest->variants[i].width, manifest->variants[i].height, debugstr_a( manifest->variants[i].codecs ),
               debugstr_a( manifest->variants[i].audio_group ), debugstr_w( manifest->variants[i].playlist.uri ) );
    for (i = 0; i < manifest->audio_count; i++)
        TRACE( "audio %u: group %s, language %s, name %s, default %d, %s.\n", i, debugstr_a( manifest->audios[i].group ),
               debugstr_a( manifest->audios[i].language ), debugstr_a( manifest->audios[i].name ),
               manifest->audios[i].is_default, debugstr_w( manifest->audios[i].playlist.uri ) );
    return S_OK;
}

/*
 * AdaptiveMediaSourceDownloadResult
 */

struct download_result
{
    IAdaptiveMediaSourceDownloadResult IAdaptiveMediaSourceDownloadResult_iface;
    IAdaptiveMediaSourceDownloadResult2 IAdaptiveMediaSourceDownloadResult2_iface;
    LONG ref;

    CRITICAL_SECTION cs;
    IUriRuntimeClass *uri;
    IInputStream *input_stream;
    IBuffer *buffer;
    HSTRING content_type;
    UINT32 extended_status;
    IReference_UINT64 *byte_range_offset;
    IReference_UINT64 *byte_range_length;
};

static inline struct download_result *impl_from_IAdaptiveMediaSourceDownloadResult( IAdaptiveMediaSourceDownloadResult *iface )
{
    return CONTAINING_RECORD( iface, struct download_result, IAdaptiveMediaSourceDownloadResult_iface );
}

static HRESULT WINAPI download_result_QueryInterface( IAdaptiveMediaSourceDownloadResult *iface, REFIID iid, void **out )
{
    struct download_result *impl = impl_from_IAdaptiveMediaSourceDownloadResult( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IAdaptiveMediaSourceDownloadResult ))
        *out = &impl->IAdaptiveMediaSourceDownloadResult_iface;
    else if (IsEqualGUID( iid, &IID_IAdaptiveMediaSourceDownloadResult2 ))
        *out = &impl->IAdaptiveMediaSourceDownloadResult2_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI download_result_AddRef( IAdaptiveMediaSourceDownloadResult *iface )
{
    struct download_result *impl = impl_from_IAdaptiveMediaSourceDownloadResult( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI download_result_Release( IAdaptiveMediaSourceDownloadResult *iface )
{
    struct download_result *impl = impl_from_IAdaptiveMediaSourceDownloadResult( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );

    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );

    if (!ref)
    {
        if (impl->uri) IUriRuntimeClass_Release( impl->uri );
        if (impl->input_stream) IInputStream_Release( impl->input_stream );
        if (impl->buffer) IBuffer_Release( impl->buffer );
        if (impl->byte_range_offset) IReference_UINT64_Release( impl->byte_range_offset );
        if (impl->byte_range_length) IReference_UINT64_Release( impl->byte_range_length );
        WindowsDeleteString( impl->content_type );
        impl->cs.DebugInfo->Spare[0] = 0;
        DeleteCriticalSection( &impl->cs );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI download_result_GetIids( IAdaptiveMediaSourceDownloadResult *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI download_result_GetRuntimeClassName( IAdaptiveMediaSourceDownloadResult *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Streaming_Adaptive_AdaptiveMediaSourceDownloadResult;
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI download_result_GetTrustLevel( IAdaptiveMediaSourceDownloadResult *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

#define DEFINE_INTERFACE_PROPERTY( prefix, iface_type, impl_from, name, type, field, addref, release ) \
    static HRESULT WINAPI prefix##_get_##name( iface_type *iface, type **value )                      \
    {                                                                                                \
        struct download_result *impl = impl_from( iface );                                           \
        TRACE( "iface %p, value %p.\n", iface, value );                                              \
        EnterCriticalSection( &impl->cs );                                                           \
        if ((*value = impl->field)) addref( *value );                                                \
        LeaveCriticalSection( &impl->cs );                                                           \
        return S_OK;                                                                                 \
    }                                                                                                \
    static HRESULT WINAPI prefix##_put_##name( iface_type *iface, type *value )                       \
    {                                                                                                \
        struct download_result *impl = impl_from( iface );                                           \
        type *old;                                                                                   \
        TRACE( "iface %p, value %p.\n", iface, value );                                              \
        if (value) addref( value );                                                                  \
        EnterCriticalSection( &impl->cs );                                                           \
        old = impl->field;                                                                           \
        impl->field = value;                                                                         \
        LeaveCriticalSection( &impl->cs );                                                           \
        if (old) release( old );                                                                     \
        return S_OK;                                                                                 \
    }

DEFINE_INTERFACE_PROPERTY( download_result, IAdaptiveMediaSourceDownloadResult, impl_from_IAdaptiveMediaSourceDownloadResult,
                           ResourceUri, IUriRuntimeClass, uri, IUriRuntimeClass_AddRef, IUriRuntimeClass_Release )
DEFINE_INTERFACE_PROPERTY( download_result, IAdaptiveMediaSourceDownloadResult, impl_from_IAdaptiveMediaSourceDownloadResult,
                           InputStream, IInputStream, input_stream, IInputStream_AddRef, IInputStream_Release )
DEFINE_INTERFACE_PROPERTY( download_result, IAdaptiveMediaSourceDownloadResult, impl_from_IAdaptiveMediaSourceDownloadResult,
                           Buffer, IBuffer, buffer, IBuffer_AddRef, IBuffer_Release )

static HRESULT WINAPI download_result_get_ContentType( IAdaptiveMediaSourceDownloadResult *iface, HSTRING *value )
{
    struct download_result *impl = impl_from_IAdaptiveMediaSourceDownloadResult( iface );
    HRESULT hr;
    TRACE( "iface %p, value %p.\n", iface, value );
    EnterCriticalSection( &impl->cs );
    hr = WindowsDuplicateString( impl->content_type, value );
    LeaveCriticalSection( &impl->cs );
    return hr;
}

static HRESULT WINAPI download_result_put_ContentType( IAdaptiveMediaSourceDownloadResult *iface, HSTRING value )
{
    struct download_result *impl = impl_from_IAdaptiveMediaSourceDownloadResult( iface );
    HSTRING copy, old;
    HRESULT hr;
    TRACE( "iface %p, value %s.\n", iface, debugstr_hstring( value ) );
    if (FAILED(hr = WindowsDuplicateString( value, &copy ))) return hr;
    EnterCriticalSection( &impl->cs );
    old = impl->content_type;
    impl->content_type = copy;
    LeaveCriticalSection( &impl->cs );
    WindowsDeleteString( old );
    return S_OK;
}

static HRESULT WINAPI download_result_get_ExtendedStatus( IAdaptiveMediaSourceDownloadResult *iface, UINT32 *value )
{
    struct download_result *impl = impl_from_IAdaptiveMediaSourceDownloadResult( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->extended_status;
    return S_OK;
}

static HRESULT WINAPI download_result_put_ExtendedStatus( IAdaptiveMediaSourceDownloadResult *iface, UINT32 value )
{
    struct download_result *impl = impl_from_IAdaptiveMediaSourceDownloadResult( iface );
    TRACE( "iface %p, value %#x.\n", iface, value );
    impl->extended_status = value;
    return S_OK;
}

static const struct IAdaptiveMediaSourceDownloadResultVtbl download_result_vtbl =
{
    /* IUnknown methods */
    download_result_QueryInterface,
    download_result_AddRef,
    download_result_Release,
    /* IInspectable methods */
    download_result_GetIids,
    download_result_GetRuntimeClassName,
    download_result_GetTrustLevel,
    /* IAdaptiveMediaSourceDownloadResult methods */
    download_result_get_ResourceUri,
    download_result_put_ResourceUri,
    download_result_get_InputStream,
    download_result_put_InputStream,
    download_result_get_Buffer,
    download_result_put_Buffer,
    download_result_get_ContentType,
    download_result_put_ContentType,
    download_result_get_ExtendedStatus,
    download_result_put_ExtendedStatus,
};

DEFINE_IINSPECTABLE( download_result2, IAdaptiveMediaSourceDownloadResult2, struct download_result, IAdaptiveMediaSourceDownloadResult_iface )

static inline struct download_result *impl_from_result2( IAdaptiveMediaSourceDownloadResult2 *iface )
{
    return impl_from_IAdaptiveMediaSourceDownloadResult2( iface );
}

DEFINE_INTERFACE_PROPERTY( download_result2, IAdaptiveMediaSourceDownloadResult2, impl_from_result2,
                           ResourceByteRangeOffset, IReference_UINT64, byte_range_offset, IReference_UINT64_AddRef, IReference_UINT64_Release )
DEFINE_INTERFACE_PROPERTY( download_result2, IAdaptiveMediaSourceDownloadResult2, impl_from_result2,
                           ResourceByteRangeLength, IReference_UINT64, byte_range_length, IReference_UINT64_AddRef, IReference_UINT64_Release )

static const struct IAdaptiveMediaSourceDownloadResult2Vtbl download_result2_vtbl =
{
    /* IUnknown methods */
    download_result2_QueryInterface,
    download_result2_AddRef,
    download_result2_Release,
    /* IInspectable methods */
    download_result2_GetIids,
    download_result2_GetRuntimeClassName,
    download_result2_GetTrustLevel,
    /* IAdaptiveMediaSourceDownloadResult2 methods */
    download_result2_get_ResourceByteRangeOffset,
    download_result2_put_ResourceByteRangeOffset,
    download_result2_get_ResourceByteRangeLength,
    download_result2_put_ResourceByteRangeLength,
};

static HRESULT download_result_create( struct download_result **out )
{
    struct download_result *impl;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IAdaptiveMediaSourceDownloadResult_iface.lpVtbl = &download_result_vtbl;
    impl->IAdaptiveMediaSourceDownloadResult2_iface.lpVtbl = &download_result2_vtbl;
    impl->ref = 1;
    InitializeCriticalSectionEx( &impl->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO );
    impl->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": download_result.cs");
    *out = impl;
    return S_OK;
}

/*
 * AdaptiveMediaSourceDownloadRequestedEventArgs and its deferral
 */

struct download_requested_args
{
    IAdaptiveMediaSourceDownloadRequestedEventArgs IAdaptiveMediaSourceDownloadRequestedEventArgs_iface;
    IAdaptiveMediaSourceDownloadRequestedEventArgs2 IAdaptiveMediaSourceDownloadRequestedEventArgs2_iface;
    IAdaptiveMediaSourceDownloadRequestedEventArgs3 IAdaptiveMediaSourceDownloadRequestedEventArgs3_iface;
    LONG ref;

    AdaptiveMediaSourceResourceType type;
    IUriRuntimeClass *uri;
    INT32 request_id;
    struct download_result *result;
    LONG pending_deferrals;
    HANDLE deferrals_done;
};

struct deferral
{
    IAdaptiveMediaSourceDownloadRequestedDeferral IAdaptiveMediaSourceDownloadRequestedDeferral_iface;
    LONG ref;
    struct download_requested_args *args;
    LONG completed;
};

static inline struct download_requested_args *impl_from_IAdaptiveMediaSourceDownloadRequestedEventArgs( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct download_requested_args, IAdaptiveMediaSourceDownloadRequestedEventArgs_iface );
}

static HRESULT WINAPI download_args_QueryInterface( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, REFIID iid, void **out )
{
    struct download_requested_args *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedEventArgs( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IAdaptiveMediaSourceDownloadRequestedEventArgs ))
        *out = &impl->IAdaptiveMediaSourceDownloadRequestedEventArgs_iface;
    else if (IsEqualGUID( iid, &IID_IAdaptiveMediaSourceDownloadRequestedEventArgs2 ))
        *out = &impl->IAdaptiveMediaSourceDownloadRequestedEventArgs2_iface;
    else if (IsEqualGUID( iid, &IID_IAdaptiveMediaSourceDownloadRequestedEventArgs3 ))
        *out = &impl->IAdaptiveMediaSourceDownloadRequestedEventArgs3_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI download_args_AddRef( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface )
{
    struct download_requested_args *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedEventArgs( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI download_args_Release( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface )
{
    struct download_requested_args *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedEventArgs( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );

    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );

    if (!ref)
    {
        if (impl->uri) IUriRuntimeClass_Release( impl->uri );
        IAdaptiveMediaSourceDownloadResult_Release( &impl->result->IAdaptiveMediaSourceDownloadResult_iface );
        CloseHandle( impl->deferrals_done );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI download_args_GetIids( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI download_args_GetRuntimeClassName( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Streaming_Adaptive_AdaptiveMediaSourceDownloadRequestedEventArgs;
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI download_args_GetTrustLevel( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI download_args_get_ResourceType( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, AdaptiveMediaSourceResourceType *value )
{
    struct download_requested_args *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedEventArgs( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->type;
    return S_OK;
}

static HRESULT WINAPI download_args_get_ResourceUri( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, IUriRuntimeClass **value )
{
    struct download_requested_args *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedEventArgs( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if ((*value = impl->uri)) IUriRuntimeClass_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI download_args_get_ResourceByteRangeOffset( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, IReference_UINT64 **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static HRESULT WINAPI download_args_get_ResourceByteRangeLength( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, IReference_UINT64 **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static HRESULT WINAPI download_args_get_Result( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, IAdaptiveMediaSourceDownloadResult **value )
{
    struct download_requested_args *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedEventArgs( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = &impl->result->IAdaptiveMediaSourceDownloadResult_iface;
    IAdaptiveMediaSourceDownloadResult_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI download_args_GetDeferral( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, IAdaptiveMediaSourceDownloadRequestedDeferral **result );

static const struct IAdaptiveMediaSourceDownloadRequestedEventArgsVtbl download_args_vtbl =
{
    /* IUnknown methods */
    download_args_QueryInterface,
    download_args_AddRef,
    download_args_Release,
    /* IInspectable methods */
    download_args_GetIids,
    download_args_GetRuntimeClassName,
    download_args_GetTrustLevel,
    /* IAdaptiveMediaSourceDownloadRequestedEventArgs methods */
    download_args_get_ResourceType,
    download_args_get_ResourceUri,
    download_args_get_ResourceByteRangeOffset,
    download_args_get_ResourceByteRangeLength,
    download_args_get_Result,
    download_args_GetDeferral,
};

DEFINE_IINSPECTABLE( download_args2, IAdaptiveMediaSourceDownloadRequestedEventArgs2, struct download_requested_args, IAdaptiveMediaSourceDownloadRequestedEventArgs_iface )

static HRESULT WINAPI download_args2_get_RequestId( IAdaptiveMediaSourceDownloadRequestedEventArgs2 *iface, INT32 *value )
{
    struct download_requested_args *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedEventArgs2( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->request_id;
    return S_OK;
}

static HRESULT WINAPI download_args2_get_Position( IAdaptiveMediaSourceDownloadRequestedEventArgs2 *iface, IReference_TimeSpan **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static const struct IAdaptiveMediaSourceDownloadRequestedEventArgs2Vtbl download_args2_vtbl =
{
    /* IUnknown methods */
    download_args2_QueryInterface,
    download_args2_AddRef,
    download_args2_Release,
    /* IInspectable methods */
    download_args2_GetIids,
    download_args2_GetRuntimeClassName,
    download_args2_GetTrustLevel,
    /* IAdaptiveMediaSourceDownloadRequestedEventArgs2 methods */
    download_args2_get_RequestId,
    download_args2_get_Position,
};

DEFINE_IINSPECTABLE( download_args3, IAdaptiveMediaSourceDownloadRequestedEventArgs3, struct download_requested_args, IAdaptiveMediaSourceDownloadRequestedEventArgs_iface )

static HRESULT WINAPI download_args3_get_ResourceDuration( IAdaptiveMediaSourceDownloadRequestedEventArgs3 *iface, IReference_TimeSpan **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static HRESULT WINAPI download_args3_get_ResourceContentType( IAdaptiveMediaSourceDownloadRequestedEventArgs3 *iface, HSTRING *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static const struct IAdaptiveMediaSourceDownloadRequestedEventArgs3Vtbl download_args3_vtbl =
{
    /* IUnknown methods */
    download_args3_QueryInterface,
    download_args3_AddRef,
    download_args3_Release,
    /* IInspectable methods */
    download_args3_GetIids,
    download_args3_GetRuntimeClassName,
    download_args3_GetTrustLevel,
    /* IAdaptiveMediaSourceDownloadRequestedEventArgs3 methods */
    download_args3_get_ResourceDuration,
    download_args3_get_ResourceContentType,
};

static inline struct deferral *impl_from_IAdaptiveMediaSourceDownloadRequestedDeferral( IAdaptiveMediaSourceDownloadRequestedDeferral *iface )
{
    return CONTAINING_RECORD( iface, struct deferral, IAdaptiveMediaSourceDownloadRequestedDeferral_iface );
}

static HRESULT WINAPI deferral_QueryInterface( IAdaptiveMediaSourceDownloadRequestedDeferral *iface, REFIID iid, void **out )
{
    struct deferral *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedDeferral( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IAdaptiveMediaSourceDownloadRequestedDeferral ))
    {
        *out = &impl->IAdaptiveMediaSourceDownloadRequestedDeferral_iface;
        IInspectable_AddRef( (IInspectable *)*out );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI deferral_AddRef( IAdaptiveMediaSourceDownloadRequestedDeferral *iface )
{
    struct deferral *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedDeferral( iface );
    return InterlockedIncrement( &impl->ref );
}

static HRESULT WINAPI deferral_Complete( IAdaptiveMediaSourceDownloadRequestedDeferral *iface );

static ULONG WINAPI deferral_Release( IAdaptiveMediaSourceDownloadRequestedDeferral *iface )
{
    struct deferral *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedDeferral( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );

    if (!ref)
    {
        /* a deferral released without Complete() completes it */
        deferral_Complete( iface );
        IAdaptiveMediaSourceDownloadRequestedEventArgs_Release( &impl->args->IAdaptiveMediaSourceDownloadRequestedEventArgs_iface );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI deferral_GetIids( IAdaptiveMediaSourceDownloadRequestedDeferral *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI deferral_GetRuntimeClassName( IAdaptiveMediaSourceDownloadRequestedDeferral *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Streaming_Adaptive_AdaptiveMediaSourceDownloadRequestedDeferral;
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI deferral_GetTrustLevel( IAdaptiveMediaSourceDownloadRequestedDeferral *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI deferral_Complete( IAdaptiveMediaSourceDownloadRequestedDeferral *iface )
{
    struct deferral *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedDeferral( iface );

    TRACE( "iface %p.\n", iface );

    if (InterlockedExchange( &impl->completed, 1 )) return S_OK;
    if (!InterlockedDecrement( &impl->args->pending_deferrals )) SetEvent( impl->args->deferrals_done );
    return S_OK;
}

static const struct IAdaptiveMediaSourceDownloadRequestedDeferralVtbl deferral_vtbl =
{
    /* IUnknown methods */
    deferral_QueryInterface,
    deferral_AddRef,
    deferral_Release,
    /* IInspectable methods */
    deferral_GetIids,
    deferral_GetRuntimeClassName,
    deferral_GetTrustLevel,
    /* IAdaptiveMediaSourceDownloadRequestedDeferral methods */
    deferral_Complete,
};

static HRESULT WINAPI download_args_GetDeferral( IAdaptiveMediaSourceDownloadRequestedEventArgs *iface, IAdaptiveMediaSourceDownloadRequestedDeferral **result )
{
    struct download_requested_args *impl = impl_from_IAdaptiveMediaSourceDownloadRequestedEventArgs( iface );
    struct deferral *deferral;

    TRACE( "iface %p, result %p.\n", iface, result );

    if (!(deferral = calloc( 1, sizeof(*deferral) ))) return E_OUTOFMEMORY;
    deferral->IAdaptiveMediaSourceDownloadRequestedDeferral_iface.lpVtbl = &deferral_vtbl;
    deferral->ref = 1;
    deferral->args = impl;
    IAdaptiveMediaSourceDownloadRequestedEventArgs_AddRef( iface );
    InterlockedIncrement( &impl->pending_deferrals );

    *result = &deferral->IAdaptiveMediaSourceDownloadRequestedDeferral_iface;
    return S_OK;
}

static HRESULT download_requested_args_create( AdaptiveMediaSourceResourceType type, const WCHAR *uri, INT32 request_id,
                                               struct download_requested_args **out )
{
    struct download_requested_args *impl;
    HRESULT hr;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IAdaptiveMediaSourceDownloadRequestedEventArgs_iface.lpVtbl = &download_args_vtbl;
    impl->IAdaptiveMediaSourceDownloadRequestedEventArgs2_iface.lpVtbl = &download_args2_vtbl;
    impl->IAdaptiveMediaSourceDownloadRequestedEventArgs3_iface.lpVtbl = &download_args3_vtbl;
    impl->ref = 1;
    impl->type = type;
    impl->request_id = request_id;
    impl->pending_deferrals = 1; /* released once the handlers have returned */

    if (!(impl->deferrals_done = CreateEventW( NULL, TRUE, FALSE, NULL ))
        || FAILED(hr = create_uri( uri, &impl->uri ))
        || FAILED(hr = download_result_create( &impl->result )))
    {
        if (impl->deferrals_done) CloseHandle( impl->deferrals_done );
        if (impl->uri) IUriRuntimeClass_Release( impl->uri );
        free( impl );
        return E_OUTOFMEMORY;
    }

    *out = impl;
    return S_OK;
}

/*
 * Reading what the application put into a download result
 */

static HRESULT read_buffer( IBuffer *buffer, BYTE **data, SIZE_T *size )
{
    IBufferByteAccess *access;
    UINT32 length;
    BYTE *bytes;
    HRESULT hr;

    if (FAILED(hr = IBuffer_get_Length( buffer, &length ))) return hr;
    if (FAILED(hr = IBuffer_QueryInterface( buffer, &IID_IBufferByteAccess, (void **)&access ))) return hr;
    if (SUCCEEDED(hr = IBufferByteAccess_Buffer( access, &bytes )))
    {
        if (!(*data = malloc( length + 1 ))) hr = E_OUTOFMEMORY;
        else
        {
            memcpy( *data, bytes, length );
            (*data)[length] = 0;
            *size = length;
        }
    }
    IBufferByteAccess_Release( access );
    return hr;
}

static HRESULT wait_async_info( IUnknown *operation )
{
    AsyncStatus status = Started;
    IAsyncInfo *info;
    HRESULT hr;
    UINT i;

    if (FAILED(hr = IUnknown_QueryInterface( operation, &IID_IAsyncInfo, (void **)&info ))) return hr;
    for (i = 0; i < 10000; i++)
    {
        if (FAILED(hr = IAsyncInfo_get_Status( info, &status )) || status != Started) break;
        Sleep( 1 );
    }
    if (SUCCEEDED(hr) && status != Completed)
    {
        if (status == Started) hr = HRESULT_FROM_WIN32( ERROR_TIMEOUT );
        else if (FAILED(IAsyncInfo_get_ErrorCode( info, &hr )) || SUCCEEDED(hr)) hr = E_FAIL;
    }
    IAsyncInfo_Release( info );
    return hr;
}

static HRESULT read_input_stream( IInputStream *stream, BYTE **data, SIZE_T *size )
{
    static const WCHAR *name = L"Windows.Storage.Streams.Buffer";
    static const UINT32 chunk = 65536;
    IAsyncOperationWithProgress_IBuffer_UINT32 *operation;
    IBufferFactory *factory;
    IBuffer *buffer, *read;
    SIZE_T capacity = 0;
    HSTRING class_str;
    BYTE *bytes;
    HRESULT hr;

    *data = NULL;
    *size = 0;

    if (FAILED(hr = WindowsCreateString( name, wcslen( name ), &class_str ))) return hr;
    hr = RoGetActivationFactory( class_str, &IID_IBufferFactory, (void **)&factory );
    WindowsDeleteString( class_str );
    if (FAILED(hr)) return hr;
    hr = IBufferFactory_Create( factory, chunk, &buffer );
    IBufferFactory_Release( factory );
    if (FAILED(hr)) return hr;

    for (;;)
    {
        SIZE_T length = 0;
        BYTE *chunk_data = NULL;

        if (FAILED(hr = IBuffer_put_Length( buffer, 0 ))) break;
        if (FAILED(hr = IInputStream_ReadAsync( stream, buffer, chunk, InputStreamOptions_None, &operation ))) break;
        if (SUCCEEDED(hr = wait_async_info( (IUnknown *)operation ))
            && SUCCEEDED(hr = IAsyncOperationWithProgress_IBuffer_UINT32_GetResults( operation, &read )))
        {
            hr = read_buffer( read, &chunk_data, &length );
            IBuffer_Release( read );
        }
        IAsyncOperationWithProgress_IBuffer_UINT32_Release( operation );
        if (FAILED(hr)) break;
        if (!length)
        {
            free( chunk_data );
            break;
        }
        if (*size + length + 1 > capacity)
        {
            capacity = max( capacity * 2, *size + length + 1 );
            if (!(bytes = realloc( *data, capacity )))
            {
                free( chunk_data );
                hr = E_OUTOFMEMORY;
                break;
            }
            *data = bytes;
        }
        memcpy( *data + *size, chunk_data, length );
        *size += length;
        (*data)[*size] = 0;
        free( chunk_data );
    }

    IBuffer_Release( buffer );
    if (FAILED(hr))
    {
        free( *data );
        *data = NULL;
        *size = 0;
    }
    return hr;
}

/*
 * AdaptiveMediaSource
 */

struct adaptive_media_source
{
    IAdaptiveMediaSource IAdaptiveMediaSource_iface;
    IAdaptiveMediaSource2 IAdaptiveMediaSource2_iface;
    IAdaptiveMediaSource3 IAdaptiveMediaSource3_iface;
    IMediaSource IMediaSource_iface;
    IClosable IClosable_iface;
    LONG ref;

    CRITICAL_SECTION cs;
    WCHAR *uri;
    struct hls_manifest manifest;
    UINT variant;      /* selected variant */
    INT audio;         /* selected audio rendition, or -1 */

    TimeSpan desired_live_offset;
    TimeSpan inbound_window;
    UINT32 initial_bitrate;
    IReference_UINT32 *desired_min_bitrate;
    IReference_UINT32 *desired_max_bitrate;
    IReference_TimeSpan *desired_seekable_window;
    LONG next_request_id;
    BOOL closed;

    struct list download_requested_handlers;
    struct list download_completed_handlers;
    struct list download_failed_handlers;
    struct list download_bitrate_changed_handlers;
    struct list playback_bitrate_changed_handlers;
};

static inline struct adaptive_media_source *impl_from_IAdaptiveMediaSource( IAdaptiveMediaSource *iface )
{
    return CONTAINING_RECORD( iface, struct adaptive_media_source, IAdaptiveMediaSource_iface );
}

static HRESULT WINAPI adaptive_QueryInterface( IAdaptiveMediaSource *iface, REFIID iid, void **out )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IAdaptiveMediaSource ))
        *out = &impl->IAdaptiveMediaSource_iface;
    else if (IsEqualGUID( iid, &IID_IAdaptiveMediaSource2 ))
        *out = &impl->IAdaptiveMediaSource2_iface;
    else if (IsEqualGUID( iid, &IID_IAdaptiveMediaSource3 ))
        *out = &impl->IAdaptiveMediaSource3_iface;
    else if (IsEqualGUID( iid, &IID_IMediaSource ))
        *out = &impl->IMediaSource_iface;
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

static ULONG WINAPI adaptive_AddRef( IAdaptiveMediaSource *iface )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI adaptive_Release( IAdaptiveMediaSource *iface )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );

    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );

    if (!ref)
    {
        typed_event_handlers_clear( &impl->download_requested_handlers );
        typed_event_handlers_clear( &impl->download_completed_handlers );
        typed_event_handlers_clear( &impl->download_failed_handlers );
        typed_event_handlers_clear( &impl->download_bitrate_changed_handlers );
        typed_event_handlers_clear( &impl->playback_bitrate_changed_handlers );
        if (impl->desired_min_bitrate) IReference_UINT32_Release( impl->desired_min_bitrate );
        if (impl->desired_max_bitrate) IReference_UINT32_Release( impl->desired_max_bitrate );
        if (impl->desired_seekable_window) IReference_TimeSpan_Release( impl->desired_seekable_window );
        hls_manifest_cleanup( &impl->manifest );
        free( impl->uri );
        impl->cs.DebugInfo->Spare[0] = 0;
        DeleteCriticalSection( &impl->cs );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI adaptive_GetIids( IAdaptiveMediaSource *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI adaptive_GetRuntimeClassName( IAdaptiveMediaSource *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Streaming_Adaptive_AdaptiveMediaSource;
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI adaptive_GetTrustLevel( IAdaptiveMediaSource *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI adaptive_get_IsLive( IAdaptiveMediaSource *iface, boolean *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = !impl->manifest.variants[impl->variant].playlist.endlist;
    return S_OK;
}

static HRESULT WINAPI adaptive_get_DesiredLiveOffset( IAdaptiveMediaSource *iface, TimeSpan *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->desired_live_offset;
    return S_OK;
}

static HRESULT WINAPI adaptive_put_DesiredLiveOffset( IAdaptiveMediaSource *iface, TimeSpan value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %I64d.\n", iface, value.Duration );
    impl->desired_live_offset = value;
    return S_OK;
}

static HRESULT WINAPI adaptive_get_InitialBitrate( IAdaptiveMediaSource *iface, UINT32 *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->initial_bitrate;
    return S_OK;
}

static HRESULT WINAPI adaptive_put_InitialBitrate( IAdaptiveMediaSource *iface, UINT32 value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %u.\n", iface, value );
    impl->initial_bitrate = value;
    return S_OK;
}

static HRESULT WINAPI adaptive_get_CurrentDownloadBitrate( IAdaptiveMediaSource *iface, UINT32 *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->manifest.variants[impl->variant].bandwidth;
    return S_OK;
}

static HRESULT WINAPI adaptive_get_CurrentPlaybackBitrate( IAdaptiveMediaSource *iface, UINT32 *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->manifest.variants[impl->variant].bandwidth;
    return S_OK;
}

static HRESULT WINAPI adaptive_get_DesiredMinBitrate( IAdaptiveMediaSource *iface, IReference_UINT32 **value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    EnterCriticalSection( &impl->cs );
    if ((*value = impl->desired_min_bitrate)) IReference_UINT32_AddRef( *value );
    LeaveCriticalSection( &impl->cs );
    return S_OK;
}

static HRESULT WINAPI adaptive_put_DesiredMinBitrate( IAdaptiveMediaSource *iface, IReference_UINT32 *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    IReference_UINT32 *old;
    TRACE( "iface %p, value %p.\n", iface, value );
    if (value) IReference_UINT32_AddRef( value );
    EnterCriticalSection( &impl->cs );
    old = impl->desired_min_bitrate;
    impl->desired_min_bitrate = value;
    LeaveCriticalSection( &impl->cs );
    if (old) IReference_UINT32_Release( old );
    return S_OK;
}

static HRESULT WINAPI adaptive_get_DesiredMaxBitrate( IAdaptiveMediaSource *iface, IReference_UINT32 **value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    EnterCriticalSection( &impl->cs );
    if ((*value = impl->desired_max_bitrate)) IReference_UINT32_AddRef( *value );
    LeaveCriticalSection( &impl->cs );
    return S_OK;
}

static HRESULT WINAPI adaptive_put_DesiredMaxBitrate( IAdaptiveMediaSource *iface, IReference_UINT32 *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    IReference_UINT32 *old;
    TRACE( "iface %p, value %p.\n", iface, value );
    if (value) IReference_UINT32_AddRef( value );
    EnterCriticalSection( &impl->cs );
    old = impl->desired_max_bitrate;
    impl->desired_max_bitrate = value;
    LeaveCriticalSection( &impl->cs );
    if (old) IReference_UINT32_Release( old );
    return S_OK;
}

static HRESULT WINAPI adaptive_get_AudioOnlyPlayback( IAdaptiveMediaSource *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = FALSE;
    return S_OK;
}

static HRESULT WINAPI adaptive_get_InboundBitsPerSecond( IAdaptiveMediaSource *iface, UINT64 *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->manifest.variants[impl->variant].bandwidth;
    return S_OK;
}

static HRESULT WINAPI adaptive_get_InboundBitsPerSecondWindow( IAdaptiveMediaSource *iface, TimeSpan *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->inbound_window;
    return S_OK;
}

static HRESULT WINAPI adaptive_put_InboundBitsPerSecondWindow( IAdaptiveMediaSource *iface, TimeSpan value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );
    TRACE( "iface %p, value %I64d.\n", iface, value.Duration );
    impl->inbound_window = value;
    return S_OK;
}

#define DEFINE_EVENT( name, handler_type, list )                                                                        \
    static HRESULT WINAPI adaptive_add_##name( IAdaptiveMediaSource *iface, handler_type *handler, EventRegistrationToken *token ) \
    {                                                                                                                   \
        struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );                                   \
        TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );                                            \
        return typed_event_handlers_append( &impl->list, (ITypedEventHandler_IInspectable_IInspectable *)handler, token ); \
    }                                                                                                                   \
    static HRESULT WINAPI adaptive_remove_##name( IAdaptiveMediaSource *iface, EventRegistrationToken token )           \
    {                                                                                                                   \
        struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource( iface );                                   \
        TRACE( "iface %p, token %#I64x.\n", iface, token.value );                                                       \
        return typed_event_handlers_remove( &impl->list, &token );                                                      \
    }

DEFINE_EVENT( DownloadBitrateChanged, ITypedEventHandler_AdaptiveMediaSource_AdaptiveMediaSourceDownloadBitrateChangedEventArgs,
              download_bitrate_changed_handlers )
DEFINE_EVENT( PlaybackBitrateChanged, ITypedEventHandler_AdaptiveMediaSource_AdaptiveMediaSourcePlaybackBitrateChangedEventArgs,
              playback_bitrate_changed_handlers )
DEFINE_EVENT( DownloadRequested, ITypedEventHandler_AdaptiveMediaSource_AdaptiveMediaSourceDownloadRequestedEventArgs,
              download_requested_handlers )
DEFINE_EVENT( DownloadCompleted, ITypedEventHandler_AdaptiveMediaSource_AdaptiveMediaSourceDownloadCompletedEventArgs,
              download_completed_handlers )
DEFINE_EVENT( DownloadFailed, ITypedEventHandler_AdaptiveMediaSource_AdaptiveMediaSourceDownloadFailedEventArgs,
              download_failed_handlers )

static HRESULT WINAPI adaptive_get_AvailableBitrates( IAdaptiveMediaSource *iface, IVectorView_UINT32 **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IAdaptiveMediaSourceVtbl adaptive_vtbl =
{
    /* IUnknown methods */
    adaptive_QueryInterface,
    adaptive_AddRef,
    adaptive_Release,
    /* IInspectable methods */
    adaptive_GetIids,
    adaptive_GetRuntimeClassName,
    adaptive_GetTrustLevel,
    /* IAdaptiveMediaSource methods */
    adaptive_get_IsLive,
    adaptive_get_DesiredLiveOffset,
    adaptive_put_DesiredLiveOffset,
    adaptive_get_InitialBitrate,
    adaptive_put_InitialBitrate,
    adaptive_get_CurrentDownloadBitrate,
    adaptive_get_CurrentPlaybackBitrate,
    adaptive_get_AvailableBitrates,
    adaptive_get_DesiredMinBitrate,
    adaptive_put_DesiredMinBitrate,
    adaptive_get_DesiredMaxBitrate,
    adaptive_put_DesiredMaxBitrate,
    adaptive_get_AudioOnlyPlayback,
    adaptive_get_InboundBitsPerSecond,
    adaptive_get_InboundBitsPerSecondWindow,
    adaptive_put_InboundBitsPerSecondWindow,
    adaptive_add_DownloadBitrateChanged,
    adaptive_remove_DownloadBitrateChanged,
    adaptive_add_PlaybackBitrateChanged,
    adaptive_remove_PlaybackBitrateChanged,
    adaptive_add_DownloadRequested,
    adaptive_remove_DownloadRequested,
    adaptive_add_DownloadCompleted,
    adaptive_remove_DownloadCompleted,
    adaptive_add_DownloadFailed,
    adaptive_remove_DownloadFailed,
};

DEFINE_IINSPECTABLE( adaptive2, IAdaptiveMediaSource2, struct adaptive_media_source, IAdaptiveMediaSource_iface )

static HRESULT WINAPI adaptive2_get_AdvancedSettings( IAdaptiveMediaSource2 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IAdaptiveMediaSource2Vtbl adaptive2_vtbl =
{
    /* IUnknown methods */
    adaptive2_QueryInterface,
    adaptive2_AddRef,
    adaptive2_Release,
    /* IInspectable methods */
    adaptive2_GetIids,
    adaptive2_GetRuntimeClassName,
    adaptive2_GetTrustLevel,
    /* IAdaptiveMediaSource2 methods */
    adaptive2_get_AdvancedSettings,
};

DEFINE_IINSPECTABLE( adaptive3, IAdaptiveMediaSource3, struct adaptive_media_source, IAdaptiveMediaSource_iface )

static HRESULT WINAPI adaptive3_get_MinLiveOffset( IAdaptiveMediaSource3 *iface, IReference_TimeSpan **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static HRESULT WINAPI adaptive3_get_MaxSeekableWindowSize( IAdaptiveMediaSource3 *iface, IReference_TimeSpan **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static HRESULT WINAPI adaptive3_get_DesiredSeekableWindowSize( IAdaptiveMediaSource3 *iface, IReference_TimeSpan **value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource3( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    EnterCriticalSection( &impl->cs );
    if ((*value = impl->desired_seekable_window)) IReference_TimeSpan_AddRef( *value );
    LeaveCriticalSection( &impl->cs );
    return S_OK;
}

static HRESULT WINAPI adaptive3_put_DesiredSeekableWindowSize( IAdaptiveMediaSource3 *iface, IReference_TimeSpan *value )
{
    struct adaptive_media_source *impl = impl_from_IAdaptiveMediaSource3( iface );
    IReference_TimeSpan *old;
    TRACE( "iface %p, value %p.\n", iface, value );
    if (value) IReference_TimeSpan_AddRef( value );
    EnterCriticalSection( &impl->cs );
    old = impl->desired_seekable_window;
    impl->desired_seekable_window = value;
    LeaveCriticalSection( &impl->cs );
    if (old) IReference_TimeSpan_Release( old );
    return S_OK;
}

/* AdaptiveMediaSourceCorrelatedTimes: nothing is correlated for local, VOD presentations. */
struct correlated_times
{
    IAdaptiveMediaSourceCorrelatedTimes IAdaptiveMediaSourceCorrelatedTimes_iface;
    LONG ref;
};

static inline struct correlated_times *impl_from_IAdaptiveMediaSourceCorrelatedTimes( IAdaptiveMediaSourceCorrelatedTimes *iface )
{
    return CONTAINING_RECORD( iface, struct correlated_times, IAdaptiveMediaSourceCorrelatedTimes_iface );
}

static HRESULT WINAPI correlated_times_QueryInterface( IAdaptiveMediaSourceCorrelatedTimes *iface, REFIID iid, void **out )
{
    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IAdaptiveMediaSourceCorrelatedTimes ))
    {
        IAdaptiveMediaSourceCorrelatedTimes_AddRef( (*out = iface) );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI correlated_times_AddRef( IAdaptiveMediaSourceCorrelatedTimes *iface )
{
    struct correlated_times *impl = impl_from_IAdaptiveMediaSourceCorrelatedTimes( iface );
    return InterlockedIncrement( &impl->ref );
}

static ULONG WINAPI correlated_times_Release( IAdaptiveMediaSourceCorrelatedTimes *iface )
{
    struct correlated_times *impl = impl_from_IAdaptiveMediaSourceCorrelatedTimes( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    if (!ref) free( impl );
    return ref;
}

static HRESULT WINAPI correlated_times_GetIids( IAdaptiveMediaSourceCorrelatedTimes *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI correlated_times_GetRuntimeClassName( IAdaptiveMediaSourceCorrelatedTimes *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Streaming_Adaptive_AdaptiveMediaSourceCorrelatedTimes;
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI correlated_times_GetTrustLevel( IAdaptiveMediaSourceCorrelatedTimes *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI correlated_times_get_Position( IAdaptiveMediaSourceCorrelatedTimes *iface, IReference_TimeSpan **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static HRESULT WINAPI correlated_times_get_PresentationTimeStamp( IAdaptiveMediaSourceCorrelatedTimes *iface, IReference_TimeSpan **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static HRESULT WINAPI correlated_times_get_ProgramDateTime( IAdaptiveMediaSourceCorrelatedTimes *iface, IReference_DateTime **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static const struct IAdaptiveMediaSourceCorrelatedTimesVtbl correlated_times_vtbl =
{
    /* IUnknown methods */
    correlated_times_QueryInterface,
    correlated_times_AddRef,
    correlated_times_Release,
    /* IInspectable methods */
    correlated_times_GetIids,
    correlated_times_GetRuntimeClassName,
    correlated_times_GetTrustLevel,
    /* IAdaptiveMediaSourceCorrelatedTimes methods */
    correlated_times_get_Position,
    correlated_times_get_PresentationTimeStamp,
    correlated_times_get_ProgramDateTime,
};

static HRESULT WINAPI adaptive3_GetCorrelatedTimes( IAdaptiveMediaSource3 *iface, IAdaptiveMediaSourceCorrelatedTimes **value )
{
    struct correlated_times *impl;

    TRACE( "iface %p, value %p.\n", iface, value );

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IAdaptiveMediaSourceCorrelatedTimes_iface.lpVtbl = &correlated_times_vtbl;
    impl->ref = 1;
    *value = &impl->IAdaptiveMediaSourceCorrelatedTimes_iface;
    return S_OK;
}

static HRESULT WINAPI adaptive3_get_Diagnostics( IAdaptiveMediaSource3 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IAdaptiveMediaSource3Vtbl adaptive3_vtbl =
{
    /* IUnknown methods */
    adaptive3_QueryInterface,
    adaptive3_AddRef,
    adaptive3_Release,
    /* IInspectable methods */
    adaptive3_GetIids,
    adaptive3_GetRuntimeClassName,
    adaptive3_GetTrustLevel,
    /* IAdaptiveMediaSource3 methods */
    adaptive3_get_MinLiveOffset,
    adaptive3_get_MaxSeekableWindowSize,
    adaptive3_get_DesiredSeekableWindowSize,
    adaptive3_put_DesiredSeekableWindowSize,
    adaptive3_get_Diagnostics,
    adaptive3_GetCorrelatedTimes,
};

DEFINE_IINSPECTABLE( adaptive_media_source, IMediaSource, struct adaptive_media_source, IAdaptiveMediaSource_iface )

static const struct IMediaSourceVtbl adaptive_media_source_vtbl =
{
    /* IUnknown methods */
    adaptive_media_source_QueryInterface,
    adaptive_media_source_AddRef,
    adaptive_media_source_Release,
    /* IInspectable methods */
    adaptive_media_source_GetIids,
    adaptive_media_source_GetRuntimeClassName,
    adaptive_media_source_GetTrustLevel,
    /* IMediaSource methods */
};

DEFINE_IINSPECTABLE( adaptive_closable, IClosable, struct adaptive_media_source, IAdaptiveMediaSource_iface )

static HRESULT WINAPI adaptive_closable_Close( IClosable *iface )
{
    struct adaptive_media_source *impl = impl_from_IClosable( iface );
    TRACE( "iface %p.\n", iface );
    impl->closed = TRUE;
    return S_OK;
}

static const struct IClosableVtbl adaptive_closable_vtbl =
{
    /* IUnknown methods */
    adaptive_closable_QueryInterface,
    adaptive_closable_AddRef,
    adaptive_closable_Release,
    /* IInspectable methods */
    adaptive_closable_GetIids,
    adaptive_closable_GetRuntimeClassName,
    adaptive_closable_GetTrustLevel,
    /* IClosable methods */
    adaptive_closable_Close,
};

static struct adaptive_media_source *unsafe_impl_from_IAdaptiveMediaSource( IAdaptiveMediaSource *iface )
{
    if (!iface || iface->lpVtbl != &adaptive_vtbl) return NULL;
    return impl_from_IAdaptiveMediaSource( iface );
}

/* Fetch one resource of the presentation, letting the application supply or redirect it
 * through DownloadRequested, as Windows does for every manifest, segment and key request. */
static HRESULT adaptive_media_source_download( struct adaptive_media_source *impl, AdaptiveMediaSourceResourceType type,
                                               const WCHAR *uri, BYTE **data, SIZE_T *size )
{
    struct download_requested_args *args;
    struct download_result *result;
    const char *origin;
    HRESULT hr;

    *data = NULL;
    *size = 0;

    if (FAILED(hr = download_requested_args_create( type, uri, InterlockedIncrement( &impl->next_request_id ), &args ))) return hr;
    result = args->result;

    typed_event_handlers_notify( &impl->download_requested_handlers, (IInspectable *)&impl->IAdaptiveMediaSource_iface,
                                 (IInspectable *)&args->IAdaptiveMediaSourceDownloadRequestedEventArgs_iface );
    if (InterlockedDecrement( &args->pending_deferrals ))
    {
        TRACE( "Waiting for the application to complete its deferrals.\n" );
        if (WaitForSingleObject( args->deferrals_done, 30000 )) WARN( "Timed out waiting for the deferrals.\n" );
    }

    EnterCriticalSection( &result->cs );
    if (result->buffer)
    {
        origin = "application buffer";
        hr = read_buffer( result->buffer, data, size );
    }
    else if (result->input_stream)
    {
        origin = "application stream";
        hr = read_input_stream( result->input_stream, data, size );
    }
    else if (result->uri)
    {
        WCHAR *redirect = uri_to_string( result->uri );
        origin = "application redirect";
        hr = redirect ? read_uri( redirect, data, size ) : E_OUTOFMEMORY;
        free( redirect );
    }
    else
    {
        origin = "default download";
        hr = read_uri( uri, data, size );
    }
    if (result->extended_status) WARN( "Application set extended status %#x.\n", result->extended_status );
    LeaveCriticalSection( &result->cs );

    /* Never log the contents: a key is a secret of the application. */
    TRACE( "request %d, type %d, %s: %s, %Iu bytes, hr %#lx.\n", args->request_id, type, debugstr_w( uri ), origin, *size, hr );

    IAdaptiveMediaSourceDownloadRequestedEventArgs_Release( &args->IAdaptiveMediaSourceDownloadRequestedEventArgs_iface );
    return hr;
}

/*
 * The presentation as one fragmented MP4 byte stream: the initialization segments of the selected
 * renditions merged into one, then every rendition's media segments in presentation order. Media
 * segments are fetched (through DownloadRequested) when first read, decrypted in place, and cached.
 */

struct rendition
{
    const struct hls_playlist *playlist;
    struct fmp4_track track;
    BCRYPT_KEY_HANDLE key;
};

struct stream_part
{
    UINT64 offset;
    UINT64 size;
    int rendition;      /* -1 for the merged initialization segment */
    UINT segment;
};

#define PRESENTATION_CACHE_SIZE 4

struct presentation_stream
{
    IMFByteStream IMFByteStream_iface;
    LONG ref;

    struct adaptive_media_source *source;
    CRITICAL_SECTION cs;
    struct rendition renditions[2];
    UINT rendition_count;
    BYTE *init;
    size_t init_size;
    struct stream_part *parts;
    UINT part_count;
    UINT64 length;
    UINT64 position;
    struct
    {
        UINT part;
        BYTE *data;
    } cache[PRESENTATION_CACHE_SIZE];
    UINT cache_next;
};

static int ecb_decrypt( void *context, unsigned char *blocks, size_t size )
{
    ULONG done;
    return BCryptDecrypt( context, blocks, size, NULL, NULL, 0, blocks, size, &done, 0 ) ? -1 : 0;
}

static HRESULT hresult_from_fmp4( int ret )
{
    switch (ret)
    {
    case FMP4_OK: return S_OK;
    case FMP4_E_NOTIMPL: return E_NOTIMPL;
    case FMP4_E_MEMORY: return E_OUTOFMEMORY;
    case FMP4_E_DECRYPT: return NTE_BAD_KEY;
    default: return MF_E_INVALID_FILE_FORMAT;
    }
}

static HRESULT uri_file_size( const WCHAR *uri, UINT64 *size )
{
    WIN32_FILE_ATTRIBUTE_DATA attributes;
    WCHAR *path;
    BOOL ret;

    if (!(path = path_from_uri( uri )))
    {
        FIXME( "Only local files are supported, cannot size %s.\n", debugstr_w( uri ) );
        return E_NOTIMPL;
    }
    ret = GetFileAttributesExW( path, GetFileExInfoStandard, &attributes );
    free( path );
    if (!ret) return HRESULT_FROM_WIN32( GetLastError() );
    *size = ((UINT64)attributes.nFileSizeHigh << 32) | attributes.nFileSizeLow;
    return S_OK;
}

static inline struct presentation_stream *impl_from_IMFByteStream( IMFByteStream *iface )
{
    return CONTAINING_RECORD( iface, struct presentation_stream, IMFByteStream_iface );
}

/* Get the clear data of a part, fetching, decrypting and caching a media segment. Called locked. */
static HRESULT presentation_stream_get_part( struct presentation_stream *impl, UINT index, const BYTE **data )
{
    const struct stream_part *part = &impl->parts[index];
    const struct rendition *rendition;
    SIZE_T size;
    BYTE *buffer;
    HRESULT hr;
    UINT i;
    int ret;

    if (part->rendition < 0)
    {
        *data = impl->init;
        return S_OK;
    }
    for (i = 0; i < PRESENTATION_CACHE_SIZE; i++)
    {
        if (impl->cache[i].data && impl->cache[i].part == index)
        {
            *data = impl->cache[i].data;
            return S_OK;
        }
    }

    rendition = &impl->renditions[part->rendition];
    if (FAILED(hr = adaptive_media_source_download( impl->source, AdaptiveMediaSourceResourceType_MediaSegment,
                                                    rendition->playlist->segments[part->segment].uri, &buffer, &size )))
        return hr;
    if (size != part->size)
    {
        ERR( "Segment %s is %Iu bytes, expected %I64u.\n", debugstr_w( rendition->playlist->segments[part->segment].uri ),
             size, part->size );
        free( buffer );
        return MF_E_INVALID_FILE_FORMAT;
    }
    if ((ret = fmp4_clear_segment( buffer, size, &rendition->track, ecb_decrypt, rendition->key )))
    {
        ERR( "Failed to clear segment %s, error %d.\n", debugstr_w( rendition->playlist->segments[part->segment].uri ), ret );
        free( buffer );
        return hresult_from_fmp4( ret );
    }

    i = impl->cache_next++ % PRESENTATION_CACHE_SIZE;
    free( impl->cache[i].data );
    impl->cache[i].data = buffer;
    impl->cache[i].part = index;
    *data = buffer;
    return S_OK;
}

static HRESULT presentation_stream_read_at( struct presentation_stream *impl, BYTE *buffer, ULONG size, UINT64 offset, ULONG *read )
{
    HRESULT hr = S_OK;

    *read = 0;
    EnterCriticalSection( &impl->cs );
    while (size && offset < impl->length)
    {
        UINT low = 0, high = impl->part_count, index;
        const struct stream_part *part;
        const BYTE *data = NULL;
        ULONG count;

        /* the last part that starts at or before offset */
        while (high - low > 1)
        {
            UINT mid = (low + high) / 2;
            if (impl->parts[mid].offset <= offset) low = mid;
            else high = mid;
        }
        index = low;
        part = &impl->parts[index];
        if (FAILED(hr = presentation_stream_get_part( impl, index, &data ))) break;

        count = min( size, part->offset + part->size - offset );
        memcpy( buffer, data + (offset - part->offset), count );
        buffer += count;
        size -= count;
        offset += count;
        *read += count;
    }
    LeaveCriticalSection( &impl->cs );

    /* a short read is still a read */
    return *read ? S_OK : hr;
}

static HRESULT WINAPI presentation_stream_QueryInterface( IMFByteStream *iface, REFIID riid, void **out )
{
    TRACE( "iface %p, riid %s, out %p.\n", iface, debugstr_guid( riid ), out );

    if (IsEqualIID( riid, &IID_IMFByteStream ) || IsEqualIID( riid, &IID_IUnknown ))
    {
        *out = iface;
        IMFByteStream_AddRef( iface );
        return S_OK;
    }

    TRACE( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( riid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI presentation_stream_AddRef( IMFByteStream *iface )
{
    struct presentation_stream *impl = impl_from_IMFByteStream( iface );
    return InterlockedIncrement( &impl->ref );
}

static ULONG WINAPI presentation_stream_Release( IMFByteStream *iface )
{
    struct presentation_stream *impl = impl_from_IMFByteStream( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    UINT i;

    if (!ref)
    {
        for (i = 0; i < PRESENTATION_CACHE_SIZE; i++) free( impl->cache[i].data );
        for (i = 0; i < impl->rendition_count; i++) if (impl->renditions[i].key) BCryptDestroyKey( impl->renditions[i].key );
        free( impl->parts );
        free( impl->init );
        IAdaptiveMediaSource_Release( &impl->source->IAdaptiveMediaSource_iface );
        impl->cs.DebugInfo->Spare[0] = 0;
        DeleteCriticalSection( &impl->cs );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI presentation_stream_GetCapabilities( IMFByteStream *iface, DWORD *capabilities )
{
    TRACE( "iface %p, capabilities %p.\n", iface, capabilities );
    *capabilities = MFBYTESTREAM_IS_READABLE | MFBYTESTREAM_IS_SEEKABLE;
    return S_OK;
}

static HRESULT WINAPI presentation_stream_GetLength( IMFByteStream *iface, QWORD *length )
{
    struct presentation_stream *impl = impl_from_IMFByteStream( iface );
    TRACE( "iface %p, length %p.\n", iface, length );
    *length = impl->length;
    return S_OK;
}

static HRESULT WINAPI presentation_stream_SetLength( IMFByteStream *iface, QWORD length )
{
    WARN( "iface %p, length %I64u: read-only stream.\n", iface, length );
    return E_NOTIMPL;
}

static HRESULT WINAPI presentation_stream_GetCurrentPosition( IMFByteStream *iface, QWORD *position )
{
    struct presentation_stream *impl = impl_from_IMFByteStream( iface );
    TRACE( "iface %p, position %p.\n", iface, position );
    EnterCriticalSection( &impl->cs );
    *position = impl->position;
    LeaveCriticalSection( &impl->cs );
    return S_OK;
}

static HRESULT WINAPI presentation_stream_SetCurrentPosition( IMFByteStream *iface, QWORD position )
{
    struct presentation_stream *impl = impl_from_IMFByteStream( iface );
    TRACE( "iface %p, position %I64u.\n", iface, position );
    EnterCriticalSection( &impl->cs );
    impl->position = position;
    LeaveCriticalSection( &impl->cs );
    return S_OK;
}

static HRESULT WINAPI presentation_stream_IsEndOfStream( IMFByteStream *iface, BOOL *end )
{
    struct presentation_stream *impl = impl_from_IMFByteStream( iface );
    TRACE( "iface %p, end %p.\n", iface, end );
    EnterCriticalSection( &impl->cs );
    *end = impl->position >= impl->length;
    LeaveCriticalSection( &impl->cs );
    return S_OK;
}

static HRESULT WINAPI presentation_stream_Read( IMFByteStream *iface, BYTE *buffer, ULONG size, ULONG *read )
{
    struct presentation_stream *impl = impl_from_IMFByteStream( iface );
    UINT64 position;
    HRESULT hr;

    TRACE( "iface %p, buffer %p, size %lu, read %p.\n", iface, buffer, size, read );

    EnterCriticalSection( &impl->cs );
    position = impl->position;
    hr = presentation_stream_read_at( impl, buffer, size, position, read );
    impl->position = position + *read;
    LeaveCriticalSection( &impl->cs );
    return hr;
}

struct async_read
{
    IUnknown IUnknown_iface;
    LONG ref;
    ULONG read;
};

static HRESULT WINAPI async_read_QueryInterface( IUnknown *iface, REFIID riid, void **out )
{
    if (IsEqualIID( riid, &IID_IUnknown ))
    {
        *out = iface;
        IUnknown_AddRef( iface );
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI async_read_AddRef( IUnknown *iface )
{
    struct async_read *op = CONTAINING_RECORD( iface, struct async_read, IUnknown_iface );
    return InterlockedIncrement( &op->ref );
}

static ULONG WINAPI async_read_Release( IUnknown *iface )
{
    struct async_read *op = CONTAINING_RECORD( iface, struct async_read, IUnknown_iface );
    ULONG ref = InterlockedDecrement( &op->ref );
    if (!ref) free( op );
    return ref;
}

static const IUnknownVtbl async_read_vtbl =
{
    async_read_QueryInterface,
    async_read_AddRef,
    async_read_Release,
};

static HRESULT WINAPI presentation_stream_BeginRead( IMFByteStream *iface, BYTE *buffer, ULONG size, IMFAsyncCallback *callback, IUnknown *state )
{
    struct async_read *op;
    IMFAsyncResult *result;
    HRESULT hr;

    TRACE( "iface %p, buffer %p, size %lu, callback %p, state %p.\n", iface, buffer, size, callback, state );

    if (!(op = calloc( 1, sizeof(*op) ))) return E_OUTOFMEMORY;
    op->IUnknown_iface.lpVtbl = &async_read_vtbl;
    op->ref = 1;

    hr = presentation_stream_Read( iface, buffer, size, &op->read );
    if (SUCCEEDED(MFCreateAsyncResult( &op->IUnknown_iface, callback, state, &result )))
    {
        /* the read is done; its status goes to the caller through the result */
        IMFAsyncResult_SetStatus( result, hr );
        MFInvokeCallback( result );
        IMFAsyncResult_Release( result );
        hr = S_OK;
    }
    else hr = E_OUTOFMEMORY;
    IUnknown_Release( &op->IUnknown_iface );
    return hr;
}

static HRESULT WINAPI presentation_stream_EndRead( IMFByteStream *iface, IMFAsyncResult *result, ULONG *read )
{
    struct async_read *op;
    IUnknown *object;
    HRESULT hr;

    TRACE( "iface %p, result %p, read %p.\n", iface, result, read );

    *read = 0;
    if (FAILED(hr = IMFAsyncResult_GetObject( result, &object ))) return hr;
    op = CONTAINING_RECORD( object, struct async_read, IUnknown_iface );
    *read = op->read;
    IUnknown_Release( object );
    return IMFAsyncResult_GetStatus( result );
}

static HRESULT WINAPI presentation_stream_Write( IMFByteStream *iface, const BYTE *data, ULONG size, ULONG *written )
{
    WARN( "iface %p: read-only stream.\n", iface );
    return E_NOTIMPL;
}

static HRESULT WINAPI presentation_stream_BeginWrite( IMFByteStream *iface, const BYTE *data, ULONG size, IMFAsyncCallback *callback, IUnknown *state )
{
    WARN( "iface %p: read-only stream.\n", iface );
    return E_NOTIMPL;
}

static HRESULT WINAPI presentation_stream_EndWrite( IMFByteStream *iface, IMFAsyncResult *result, ULONG *written )
{
    WARN( "iface %p: read-only stream.\n", iface );
    return E_NOTIMPL;
}

static HRESULT WINAPI presentation_stream_Seek( IMFByteStream *iface, MFBYTESTREAM_SEEK_ORIGIN origin, LONGLONG offset, DWORD flags, QWORD *current )
{
    struct presentation_stream *impl = impl_from_IMFByteStream( iface );
    HRESULT hr = S_OK;

    TRACE( "iface %p, origin %d, offset %I64d, flags %#lx, current %p.\n", iface, origin, offset, flags, current );

    EnterCriticalSection( &impl->cs );
    switch (origin)
    {
    case msoBegin: impl->position = offset; break;
    case msoCurrent: impl->position += offset; break;
    default: hr = E_INVALIDARG; break;
    }
    if (current) *current = impl->position;
    LeaveCriticalSection( &impl->cs );
    return hr;
}

static HRESULT WINAPI presentation_stream_Flush( IMFByteStream *iface )
{
    TRACE( "iface %p.\n", iface );
    return S_OK;
}

static HRESULT WINAPI presentation_stream_Close( IMFByteStream *iface )
{
    TRACE( "iface %p.\n", iface );
    return S_OK;
}

static const IMFByteStreamVtbl presentation_stream_vtbl =
{
    presentation_stream_QueryInterface,
    presentation_stream_AddRef,
    presentation_stream_Release,
    presentation_stream_GetCapabilities,
    presentation_stream_GetLength,
    presentation_stream_SetLength,
    presentation_stream_GetCurrentPosition,
    presentation_stream_SetCurrentPosition,
    presentation_stream_IsEndOfStream,
    presentation_stream_Read,
    presentation_stream_BeginRead,
    presentation_stream_EndRead,
    presentation_stream_Write,
    presentation_stream_BeginWrite,
    presentation_stream_EndWrite,
    presentation_stream_Seek,
    presentation_stream_Flush,
    presentation_stream_Close,
};

/* Fetch a rendition's initialization segment and, if it is protected, its key. */
static HRESULT rendition_init( struct adaptive_media_source *source, struct rendition *rendition, BYTE **init, SIZE_T *init_size )
{
    const struct hls_playlist *playlist = rendition->playlist;
    SIZE_T size;
    BYTE *key;
    HRESULT hr;
    int ret;

    if (!playlist->map_uri)
    {
        FIXME( "Media playlist %s has no initialization segment (MPEG-TS segments are not supported).\n", debugstr_w( playlist->uri ) );
        return E_NOTIMPL;
    }
    if (FAILED(hr = adaptive_media_source_download( source, AdaptiveMediaSourceResourceType_InitializationSegment,
                                                    playlist->map_uri, init, init_size )))
        return hr;
    if ((ret = fmp4_clear_init( *init, *init_size, &rendition->track )))
    {
        ERR( "Failed to read initialization segment %s, error %d.\n", debugstr_w( playlist->map_uri ), ret );
        return hresult_from_fmp4( ret );
    }
    if (!rendition->track.scheme || !rendition->track.is_protected) return S_OK;

    if (!playlist->key_uri || strcmp( playlist->key_method, "SAMPLE-AES" ))
    {
        FIXME( "Protected track with key method %s is not supported.\n", debugstr_a( playlist->key_method ) );
        return E_NOTIMPL;
    }
    if (FAILED(hr = adaptive_media_source_download( source, AdaptiveMediaSourceResourceType_Key, playlist->key_uri, &key, &size )))
        return hr;
    if (size != 16)
    {
        ERR( "Key of %Iu bytes, expected 16.\n", size );
        hr = NTE_BAD_KEY;
    }
    else if (BCryptGenerateSymmetricKey( BCRYPT_AES_ECB_ALG_HANDLE, &rendition->key, NULL, 0, key, size, 0 ))
        hr = NTE_BAD_KEY;
    SecureZeroMemory( key, size );
    free( key );
    return hr;
}

static HRESULT presentation_stream_create( struct adaptive_media_source *source, IMFByteStream **out )
{
    const unsigned char *inits[2] = {0};
    size_t init_sizes[2] = {0};
    struct presentation_stream *impl;
    double times[2] = {0};
    UINT i, next[2] = {0}, total = 1;
    BYTE *init;
    SIZE_T init_size;
    HRESULT hr = S_OK;
    int ret;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IMFByteStream_iface.lpVtbl = &presentation_stream_vtbl;
    impl->ref = 1;
    impl->source = source;
    IAdaptiveMediaSource_AddRef( &source->IAdaptiveMediaSource_iface );
    InitializeCriticalSectionEx( &impl->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO );
    impl->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": presentation_stream.cs");

    impl->renditions[impl->rendition_count++].playlist = &source->manifest.variants[source->variant].playlist;
    if (source->audio >= 0) impl->renditions[impl->rendition_count++].playlist = &source->manifest.audios[source->audio].playlist;

    for (i = 0; i < impl->rendition_count && SUCCEEDED(hr); i++)
    {
        if (SUCCEEDED(hr = rendition_init( source, &impl->renditions[i], &init, &init_size )))
        {
            inits[i] = init;
            init_sizes[i] = init_size;
            total += impl->renditions[i].playlist->segment_count;
        }
    }
    if (SUCCEEDED(hr) && (ret = fmp4_merge_inits( inits, init_sizes, impl->rendition_count, &impl->init, &impl->init_size )))
        hr = hresult_from_fmp4( ret );
    for (i = 0; i < impl->rendition_count; i++) free( (void *)inits[i] );

    /* the parts: the merged initialization segment, then the media segments in presentation order */
    if (SUCCEEDED(hr) && !(impl->parts = calloc( total, sizeof(*impl->parts) ))) hr = E_OUTOFMEMORY;
    if (SUCCEEDED(hr))
    {
        impl->parts[0].size = impl->init_size;
        impl->parts[0].rendition = -1;
        impl->part_count = 1;
        impl->length = impl->init_size;
    }
    while (SUCCEEDED(hr) && impl->part_count < total)
    {
        struct stream_part *part = &impl->parts[impl->part_count];
        const struct hls_playlist *playlist;
        int r = -1;

        for (i = 0; i < impl->rendition_count; i++)
        {
            if (next[i] >= impl->renditions[i].playlist->segment_count) continue;
            if (r < 0 || times[i] < times[r]) r = i;
        }
        playlist = impl->renditions[r].playlist;
        part->rendition = r;
        part->segment = next[r];
        part->offset = impl->length;
        if (FAILED(hr = uri_file_size( playlist->segments[part->segment].uri, &part->size ))) break;
        times[r] += playlist->segments[next[r]++].duration;
        impl->length += part->size;
        impl->part_count++;
    }

    if (FAILED(hr))
    {
        WARN( "Failed to create the presentation stream, hr %#lx.\n", hr );
        IMFByteStream_Release( &impl->IMFByteStream_iface );
        return hr;
    }

    TRACE( "Presentation stream %p: %u renditions, %u parts, %I64u bytes.\n", impl, impl->rendition_count, impl->part_count, impl->length );
    *out = &impl->IMFByteStream_iface;
    return S_OK;
}

/* Stage 2 diagnostic: decode the start of the presentation with Media Foundation and report how it went. */
static void presentation_check_decode( IMFByteStream *stream )
{
    UINT video_frames = 0, audio_samples = 0, errors = 0, i;
    IMFSourceResolver *resolver = NULL;
    IMFMediaSource *media_source = NULL;
    IMFSourceReader *reader = NULL;
    MF_OBJECT_TYPE object_type;
    UINT32 width = 0, height = 0;
    IUnknown *object = NULL;
    LONGLONG last_time = 0;
    HRESULT hr;

    if (FAILED(hr = MFStartup( MF_VERSION, MFSTARTUP_FULL ))) goto done;
    if (FAILED(hr = MFCreateSourceResolver( &resolver ))) goto done;
    if (FAILED(hr = IMFSourceResolver_CreateObjectFromByteStream( resolver, stream, L"adaptive.mp4", MF_RESOLUTION_MEDIASOURCE,
                                                                  NULL, &object_type, &object )))
        goto done;
    if (FAILED(hr = IUnknown_QueryInterface( object, &IID_IMFMediaSource, (void **)&media_source ))) goto done;
    if (FAILED(hr = MFCreateSourceReaderFromMediaSource( media_source, NULL, &reader ))) goto done;

    for (i = 0; ; i++)
    {
        IMFMediaType *native, *output;
        GUID major;

        if (FAILED(IMFSourceReader_GetNativeMediaType( reader, i, 0, &native ))) break;
        IMFMediaType_GetMajorType( native, &major );
        if (SUCCEEDED(MFCreateMediaType( &output )))
        {
            IMFMediaType_SetGUID( output, &MF_MT_MAJOR_TYPE, &major );
            if (IsEqualGUID( &major, &MFMediaType_Video ))
            {
                UINT64 frame_size = 0;
                IMFMediaType_GetUINT64( native, &MF_MT_FRAME_SIZE, &frame_size );
                width = frame_size >> 32;
                height = (UINT32)frame_size;
                IMFMediaType_SetGUID( output, &MF_MT_SUBTYPE, &MFVideoFormat_NV12 );
            }
            else IMFMediaType_SetGUID( output, &MF_MT_SUBTYPE, &MFAudioFormat_Float );
            hr = IMFSourceReader_SetCurrentMediaType( reader, i, NULL, output );
            if (FAILED(hr)) WARN( "stream %u: SetCurrentMediaType hr %#lx.\n", i, hr );
            IMFMediaType_Release( output );
        }
        IMFMediaType_Release( native );
    }

    for (i = 0; i < 1000 && video_frames < 120; i++)
    {
        DWORD index, flags;
        IMFSample *sample = NULL;
        LONGLONG time;

        hr = IMFSourceReader_ReadSample( reader, MF_SOURCE_READER_ANY_STREAM, 0, &index, &flags, &time, &sample );
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) { errors++; break; }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;
        if (index == 0) video_frames++;
        else audio_samples++;
        last_time = time;
        IMFSample_Release( sample );
    }

done:
    FIXME( "Stage 2 decode check: hr %#lx, video %ux%u, %u video frames and %u audio buffers decoded up to %.3f s, %u errors.\n",
           hr, width, height, video_frames, audio_samples, last_time / 1e7, errors );
    if (reader) IMFSourceReader_Release( reader );
    if (media_source)
    {
        IMFMediaSource_Shutdown( media_source );
        IMFMediaSource_Release( media_source );
    }
    if (object) IUnknown_Release( object );
    if (resolver) IMFSourceResolver_Release( resolver );
    MFShutdown();
}

static void CALLBACK adaptive_media_source_open_cb( TP_CALLBACK_INSTANCE *instance, void *context )
{
    struct adaptive_media_source *impl = context;
    IMFByteStream *stream;
    HRESULT hr;

    if (SUCCEEDED(hr = presentation_stream_create( impl, &stream )))
    {
        presentation_check_decode( stream );
        IMFByteStream_Release( stream );
    }
    else ERR( "Failed to open %s, hr %#lx.\n", debugstr_w( impl->uri ), hr );

    FIXME( "Playback of %s is not implemented yet.\n", debugstr_w( impl->uri ) );
    IAdaptiveMediaSource_Release( &impl->IAdaptiveMediaSource_iface );
}

HRESULT adaptive_media_source_open( IAdaptiveMediaSource *iface )
{
    struct adaptive_media_source *impl = unsafe_impl_from_IAdaptiveMediaSource( iface );

    TRACE( "iface %p.\n", iface );

    if (!impl) return E_INVALIDARG;

    IAdaptiveMediaSource_AddRef( iface );
    if (!TrySubmitThreadpoolCallback( adaptive_media_source_open_cb, impl, NULL ))
    {
        IAdaptiveMediaSource_Release( iface );
        return HRESULT_FROM_WIN32( GetLastError() );
    }
    return S_OK;
}

static HRESULT adaptive_media_source_create( const WCHAR *uri, AdaptiveMediaSourceCreationStatus *status, struct adaptive_media_source **out )
{
    struct adaptive_media_source *impl;
    SIZE_T size;
    BYTE *data;
    HRESULT hr;
    UINT i;

    *out = NULL;
    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IAdaptiveMediaSource_iface.lpVtbl = &adaptive_vtbl;
    impl->IAdaptiveMediaSource2_iface.lpVtbl = &adaptive2_vtbl;
    impl->IAdaptiveMediaSource3_iface.lpVtbl = &adaptive3_vtbl;
    impl->IMediaSource_iface.lpVtbl = &adaptive_media_source_vtbl;
    impl->IClosable_iface.lpVtbl = &adaptive_closable_vtbl;
    impl->ref = 1;
    impl->audio = -1;
    impl->inbound_window.Duration = 30 * 10000000;
    InitializeCriticalSectionEx( &impl->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO );
    impl->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": adaptive_media_source.cs");
    list_init( &impl->download_requested_handlers );
    list_init( &impl->download_completed_handlers );
    list_init( &impl->download_failed_handlers );
    list_init( &impl->download_bitrate_changed_handlers );
    list_init( &impl->playback_bitrate_changed_handlers );

    if (!(impl->uri = wcsdup_n( uri, wcslen( uri ) )))
    {
        IAdaptiveMediaSource_Release( &impl->IAdaptiveMediaSource_iface );
        return E_OUTOFMEMORY;
    }

    /* The manifest is downloaded before the application can subscribe to DownloadRequested. */
    if (FAILED(hr = read_uri( uri, &data, &size )))
    {
        WARN( "Failed to read the manifest %s, hr %#lx.\n", debugstr_w( uri ), hr );
        *status = AdaptiveMediaSourceCreationStatus_ManifestDownloadFailure;
        IAdaptiveMediaSource_Release( &impl->IAdaptiveMediaSource_iface );
        return S_OK;
    }
    hr = hls_parse_manifest( &impl->manifest, uri, (char *)data );
    free( data );
    if (FAILED(hr))
    {
        WARN( "Failed to parse the manifest %s, hr %#lx.\n", debugstr_w( uri ), hr );
        *status = AdaptiveMediaSourceCreationStatus_UnsupportedManifestContentType;
        IAdaptiveMediaSource_Release( &impl->IAdaptiveMediaSource_iface );
        return S_OK;
    }

    /* Local presentations: start with the best variant. */
    for (i = 1; i < impl->manifest.variant_count; i++)
        if (impl->manifest.variants[i].bandwidth > impl->manifest.variants[impl->variant].bandwidth) impl->variant = i;
    for (i = 0; i < impl->manifest.audio_count; i++)
    {
        if (strcmp( impl->manifest.audios[i].group, impl->manifest.variants[impl->variant].audio_group )) continue;
        if (impl->audio < 0 || impl->manifest.audios[i].is_default) impl->audio = i;
    }
    impl->initial_bitrate = impl->manifest.variants[impl->variant].bandwidth;

    if (!impl->manifest.variants[impl->variant].playlist.segment_count
        && FAILED(hr = hls_load_media_playlist( &impl->manifest.variants[impl->variant].playlist )))
    {
        WARN( "Failed to load the media playlist, hr %#lx.\n", hr );
        *status = AdaptiveMediaSourceCreationStatus_ManifestParseFailure;
        IAdaptiveMediaSource_Release( &impl->IAdaptiveMediaSource_iface );
        return S_OK;
    }
    if (impl->audio >= 0 && FAILED(hr = hls_load_media_playlist( &impl->manifest.audios[impl->audio].playlist )))
    {
        WARN( "Failed to load the audio playlist, hr %#lx.\n", hr );
        impl->audio = -1;
    }

    TRACE( "Created source %p for %s: variant %u, audio %d.\n", impl, debugstr_w( uri ), impl->variant, impl->audio );
    *status = AdaptiveMediaSourceCreationStatus_Success;
    *out = impl;
    return S_OK;
}

/*
 * AdaptiveMediaSourceCreationResult
 */

struct creation_result
{
    IAdaptiveMediaSourceCreationResult IAdaptiveMediaSourceCreationResult_iface;
    IAdaptiveMediaSourceCreationResult2 IAdaptiveMediaSourceCreationResult2_iface;
    LONG ref;

    AdaptiveMediaSourceCreationStatus status;
    HRESULT extended_error;
    IAdaptiveMediaSource *source;
};

static inline struct creation_result *impl_from_IAdaptiveMediaSourceCreationResult( IAdaptiveMediaSourceCreationResult *iface )
{
    return CONTAINING_RECORD( iface, struct creation_result, IAdaptiveMediaSourceCreationResult_iface );
}

static HRESULT WINAPI creation_result_QueryInterface( IAdaptiveMediaSourceCreationResult *iface, REFIID iid, void **out )
{
    struct creation_result *impl = impl_from_IAdaptiveMediaSourceCreationResult( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IAdaptiveMediaSourceCreationResult ))
        *out = &impl->IAdaptiveMediaSourceCreationResult_iface;
    else if (IsEqualGUID( iid, &IID_IAdaptiveMediaSourceCreationResult2 ))
        *out = &impl->IAdaptiveMediaSourceCreationResult2_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }
    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI creation_result_AddRef( IAdaptiveMediaSourceCreationResult *iface )
{
    struct creation_result *impl = impl_from_IAdaptiveMediaSourceCreationResult( iface );
    return InterlockedIncrement( &impl->ref );
}

static ULONG WINAPI creation_result_Release( IAdaptiveMediaSourceCreationResult *iface )
{
    struct creation_result *impl = impl_from_IAdaptiveMediaSourceCreationResult( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );

    if (!ref)
    {
        if (impl->source) IAdaptiveMediaSource_Release( impl->source );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI creation_result_GetIids( IAdaptiveMediaSourceCreationResult *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI creation_result_GetRuntimeClassName( IAdaptiveMediaSourceCreationResult *iface, HSTRING *class_name )
{
    static const WCHAR *name = RuntimeClass_Windows_Media_Streaming_Adaptive_AdaptiveMediaSourceCreationResult;
    return WindowsCreateString( name, wcslen( name ), class_name );
}

static HRESULT WINAPI creation_result_GetTrustLevel( IAdaptiveMediaSourceCreationResult *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI creation_result_get_Status( IAdaptiveMediaSourceCreationResult *iface, AdaptiveMediaSourceCreationStatus *value )
{
    struct creation_result *impl = impl_from_IAdaptiveMediaSourceCreationResult( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->status;
    return S_OK;
}

static HRESULT WINAPI creation_result_get_MediaSource( IAdaptiveMediaSourceCreationResult *iface, IAdaptiveMediaSource **value )
{
    struct creation_result *impl = impl_from_IAdaptiveMediaSourceCreationResult( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if ((*value = impl->source)) IAdaptiveMediaSource_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI creation_result_get_HttpResponseMessage( IAdaptiveMediaSourceCreationResult *iface, IInspectable **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = NULL;
    return S_OK;
}

static const struct IAdaptiveMediaSourceCreationResultVtbl creation_result_vtbl =
{
    /* IUnknown methods */
    creation_result_QueryInterface,
    creation_result_AddRef,
    creation_result_Release,
    /* IInspectable methods */
    creation_result_GetIids,
    creation_result_GetRuntimeClassName,
    creation_result_GetTrustLevel,
    /* IAdaptiveMediaSourceCreationResult methods */
    creation_result_get_Status,
    creation_result_get_MediaSource,
    creation_result_get_HttpResponseMessage,
};

DEFINE_IINSPECTABLE( creation_result2, IAdaptiveMediaSourceCreationResult2, struct creation_result, IAdaptiveMediaSourceCreationResult_iface )

static HRESULT WINAPI creation_result2_get_ExtendedError( IAdaptiveMediaSourceCreationResult2 *iface, HRESULT *value )
{
    struct creation_result *impl = impl_from_IAdaptiveMediaSourceCreationResult2( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    *value = impl->extended_error;
    return S_OK;
}

static const struct IAdaptiveMediaSourceCreationResult2Vtbl creation_result2_vtbl =
{
    /* IUnknown methods */
    creation_result2_QueryInterface,
    creation_result2_AddRef,
    creation_result2_Release,
    /* IInspectable methods */
    creation_result2_GetIids,
    creation_result2_GetRuntimeClassName,
    creation_result2_GetTrustLevel,
    /* IAdaptiveMediaSourceCreationResult2 methods */
    creation_result2_get_ExtendedError,
};

/*
 * Statics
 */

struct adaptive_media_source_statics
{
    IActivationFactory IActivationFactory_iface;
    IAdaptiveMediaSourceStatics IAdaptiveMediaSourceStatics_iface;
    LONG ref;
};

static inline struct adaptive_media_source_statics *impl_from_IActivationFactory( IActivationFactory *iface )
{
    return CONTAINING_RECORD( iface, struct adaptive_media_source_statics, IActivationFactory_iface );
}

static HRESULT WINAPI factory_QueryInterface( IActivationFactory *iface, REFIID iid, void **out )
{
    struct adaptive_media_source_statics *impl = impl_from_IActivationFactory( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IInspectable ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IActivationFactory ))
        *out = &impl->IActivationFactory_iface;
    else if (IsEqualGUID( iid, &IID_IAdaptiveMediaSourceStatics ))
        *out = &impl->IAdaptiveMediaSourceStatics_iface;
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
    struct adaptive_media_source_statics *impl = impl_from_IActivationFactory( iface );
    return InterlockedIncrement( &impl->ref );
}

static ULONG WINAPI factory_Release( IActivationFactory *iface )
{
    struct adaptive_media_source_statics *impl = impl_from_IActivationFactory( iface );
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
    FIXME( "iface %p, instance %p: AdaptiveMediaSource has no default constructor.\n", iface, instance );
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

DEFINE_IINSPECTABLE( statics, IAdaptiveMediaSourceStatics, struct adaptive_media_source_statics, IActivationFactory_iface )

static HRESULT WINAPI statics_IsContentTypeSupported( IAdaptiveMediaSourceStatics *iface, HSTRING content_type, boolean *result )
{
    static const WCHAR *hls_types[] =
    {
        L"application/vnd.apple.mpegurl", L"application/x-mpegurl", L"audio/mpegurl", L"audio/x-mpegurl",
    };
    const WCHAR *type = WindowsGetStringRawBuffer( content_type, NULL );
    UINT i;

    TRACE( "iface %p, content_type %s, result %p.\n", iface, debugstr_hstring( content_type ), result );

    *result = FALSE;
    for (i = 0; i < ARRAY_SIZE(hls_types); i++) if (!wcsicmp( type, hls_types[i] )) *result = TRUE;
    if (!*result) FIXME( "Content type %s is not supported.\n", debugstr_w( type ) );
    return S_OK;
}

static HRESULT create_from_uri_async( IUnknown *invoker, IUnknown *param, PROPVARIANT *result, BOOL called_async )
{
    IUriRuntimeClass *uri = (IUriRuntimeClass *)param;
    struct adaptive_media_source *source = NULL;
    struct creation_result *creation;
    WCHAR *uri_str;
    HRESULT hr;

    if (!called_async) return STATUS_PENDING;

    if (!(creation = calloc( 1, sizeof(*creation) ))) return E_OUTOFMEMORY;
    creation->IAdaptiveMediaSourceCreationResult_iface.lpVtbl = &creation_result_vtbl;
    creation->IAdaptiveMediaSourceCreationResult2_iface.lpVtbl = &creation_result2_vtbl;
    creation->ref = 1;

    if (!(uri_str = uri_to_string( uri ))) hr = E_OUTOFMEMORY;
    else hr = adaptive_media_source_create( uri_str, &creation->status, &source );
    free( uri_str );

    if (FAILED(hr)) creation->status = AdaptiveMediaSourceCreationStatus_UnknownFailure;
    creation->extended_error = hr;
    if (source) creation->source = &source->IAdaptiveMediaSource_iface;

    TRACE( "%s: status %d, source %p.\n", debugstr_uri( uri ), creation->status, source );

    result->vt = VT_UNKNOWN;
    result->punkVal = (IUnknown *)&creation->IAdaptiveMediaSourceCreationResult_iface;
    return S_OK;
}

static HRESULT WINAPI statics_CreateFromUriAsync( IAdaptiveMediaSourceStatics *iface, IUriRuntimeClass *uri,
                                                  IAsyncOperation_AdaptiveMediaSourceCreationResult **result )
{
    TRACE( "iface %p, uri %s, result %p.\n", iface, debugstr_uri( uri ), result );

    if (!uri) return E_POINTER;
    return async_operation_inspectable_create( &IID_IAsyncOperation_AdaptiveMediaSourceCreationResult, (IUnknown *)iface,
                                               (IUnknown *)uri, create_from_uri_async, (IAsyncOperation_IInspectable **)result );
}

static HRESULT WINAPI statics_CreateFromUriWithDownloaderAsync( IAdaptiveMediaSourceStatics *iface, IUriRuntimeClass *uri, IInspectable *httpclient,
                                                                IAsyncOperation_AdaptiveMediaSourceCreationResult **result )
{
    FIXME( "iface %p, uri %s, httpclient %p: ignoring the HttpClient.\n", iface, debugstr_uri( uri ), httpclient );
    return statics_CreateFromUriAsync( iface, uri, result );
}

static HRESULT WINAPI statics_CreateFromStreamAsync( IAdaptiveMediaSourceStatics *iface, IInputStream *stream, IUriRuntimeClass *uri, HSTRING content_type, IAsyncOperation_AdaptiveMediaSourceCreationResult **result )
{
    FIXME( "iface %p, stream %p, uri %p, content_type %s, result %p stub!\n", iface, stream, uri, debugstr_hstring( content_type ), result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromStreamWithDownloaderAsync( IAdaptiveMediaSourceStatics *iface, IInputStream *stream, IUriRuntimeClass *uri, HSTRING content_type, IInspectable *httpclient, IAsyncOperation_AdaptiveMediaSourceCreationResult **result )
{
    FIXME( "iface %p, stream %p, uri %p, content_type %s, httpclient %p, result %p stub!\n", iface, stream, uri, debugstr_hstring( content_type ), httpclient, result );
    return E_NOTIMPL;
}

static const struct IAdaptiveMediaSourceStaticsVtbl statics_vtbl =
{
    /* IUnknown methods */
    statics_QueryInterface,
    statics_AddRef,
    statics_Release,
    /* IInspectable methods */
    statics_GetIids,
    statics_GetRuntimeClassName,
    statics_GetTrustLevel,
    /* IAdaptiveMediaSourceStatics methods */
    statics_IsContentTypeSupported,
    statics_CreateFromUriAsync,
    statics_CreateFromUriWithDownloaderAsync,
    statics_CreateFromStreamAsync,
    statics_CreateFromStreamWithDownloaderAsync,
};

static struct adaptive_media_source_statics adaptive_media_source_statics =
{
    {&factory_vtbl},
    {&statics_vtbl},
    1,
};

IActivationFactory *adaptive_media_source_factory = &adaptive_media_source_statics.IActivationFactory_iface;
