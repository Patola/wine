/*
 * Fragmented MP4 (ISO BMFF) helpers for adaptive streaming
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

#ifndef __WINE_WINDOWS_MEDIA_PLAYBACK_MEDIAPLAYER_FMP4_H
#define __WINE_WINDOWS_MEDIA_PLAYBACK_MEDIAPLAYER_FMP4_H

#include <stddef.h>

/* What an initialization segment says about its (single) track. */
struct fmp4_track
{
    unsigned int track_id;
    unsigned int handler;               /* 'vide', 'soun', ... */
    unsigned int format;                /* original sample entry type, 'avc1', 'mp4a', ... */
    unsigned int scheme;                /* 'cbcs', 'cenc', ...; 0 when the track is clear */
    int is_protected;                   /* tenc default_isProtected */
    unsigned char crypt_byte_block;
    unsigned char skip_byte_block;
    unsigned char iv_size;              /* per-sample IV size; 0 with a constant IV */
    unsigned char constant_iv_size;
    unsigned char constant_iv[16];
    unsigned char kid[16];
    unsigned int default_sample_size;   /* from trex */
    unsigned int width, height;         /* video sample entry */
    unsigned int channels;              /* audio sample entry */
    unsigned int sample_size;
    unsigned int sample_rate;
};

/* AES-ECB decryption of SIZE bytes (a multiple of 16) in place, with the track's key. */
typedef int (*fmp4_decrypt_blocks)( void *context, unsigned char *blocks, size_t size );

#define FMP4_OK          0
#define FMP4_E_FORMAT   -1  /* malformed or unexpected box layout */
#define FMP4_E_NOTIMPL  -2  /* valid, but not supported (scheme, layout) */
#define FMP4_E_MEMORY   -3
#define FMP4_E_DECRYPT  -4

/* Turn an initialization segment into a clear one, in place: a protected sample entry gets its
 * original format back and its sinf box becomes a free box, pssh boxes too. Fills TRACK. */
int fmp4_clear_init( unsigned char *data, size_t size, struct fmp4_track *track );

/* Merge the clear initialization segments of single-track renditions into one with all the tracks.
 * The result is allocated with malloc. */
int fmp4_merge_inits( const unsigned char *const *inits, const size_t *sizes, unsigned int count,
                      unsigned char **out, size_t *out_size );

/* Decrypt a media segment in place with the protection of TRACK, and turn the boxes that do not
 * survive concatenation into free boxes (styp, sidx, emsg, prft, and the CENC auxiliary data). */
int fmp4_clear_segment( unsigned char *data, size_t size, const struct fmp4_track *track,
                        fmp4_decrypt_blocks decrypt, void *context );

#endif /* __WINE_WINDOWS_MEDIA_PLAYBACK_MEDIAPLAYER_FMP4_H */
