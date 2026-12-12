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

/*
 * HLS and DASH renditions are fragmented MP4: an initialization segment (ftyp + moov) and media
 * segments (moof + mdat). Concatenating a rendition's initialization segment with its media
 * segments gives a valid fragmented MP4 file, and the initialization segments of separate video
 * and audio renditions merge into one moov with both tracks.
 *
 * Common Encryption (ISO/IEC 23001-7) is undone in place: samples keep their size, protected
 * sample entries get their original format back (from frma), and the boxes describing the
 * encryption become free boxes. Only the 'cbcs' scheme (AES-CBC with a pattern, used by HLS
 * SAMPLE-AES in fMP4) is supported: each subsample's protected range is decrypted from the
 * sample's IV, crypt_byte_block blocks at a time with skip_byte_block clear blocks between them;
 * a trailing partial block is clear. A 0:0 pattern means every full block is encrypted.
 *
 * This file only depends on the C library so that it can be tested outside of Wine.
 */

#include <stdlib.h>
#include <string.h>

#include "fmp4.h"

#ifdef FMP4_NATIVE_TEST
#include <stdio.h>
#define TRACE(...) do { if (getenv( "FMP4_TRACE" )) fprintf( stderr, __VA_ARGS__ ); } while (0)
#define WARN(...) fprintf( stderr, __VA_ARGS__ )
#define FIXME(...) fprintf( stderr, __VA_ARGS__ )
#else
#include <stdarg.h>
#include "windef.h"
#include "winbase.h"
#include "wine/debug.h"
WINE_DEFAULT_DEBUG_CHANNEL(mediaplayer);
#endif

#define BOX(a, b, c, d) (((unsigned int)(a) << 24) | ((b) << 16) | ((c) << 8) | (d))

static unsigned int rd16( const unsigned char *p ) { return (p[0] << 8) | p[1]; }
static unsigned int rd32( const unsigned char *p ) { return ((unsigned int)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static unsigned long long rd64( const unsigned char *p ) { return ((unsigned long long)rd32( p ) << 32) | rd32( p + 4 ); }

static void wr32( unsigned char *p, unsigned int v )
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static const char *debugstr_box( unsigned int type )
{
    static char buffers[4][5];
    static unsigned int index;
    char *buf = buffers[index++ % 4];
    unsigned int i;
    for (i = 0; i < 4; i++)
    {
        unsigned char c = type >> (24 - 8 * i);
        buf[i] = (c >= 0x20 && c < 0x7f) ? c : '?';
    }
    buf[4] = 0;
    return buf;
}

struct box
{
    size_t offset;  /* of the box header */
    size_t header;  /* header size: 8 or 16 */
    size_t size;    /* including the header */
    unsigned int type;
};

static size_t box_payload( const struct box *box ) { return box->offset + box->header; }
static size_t box_end( const struct box *box ) { return box->offset + box->size; }

/* Read the box at *POS, which must end before END. Returns 1, 0 at END, or FMP4_E_FORMAT. */
static int next_box( const unsigned char *data, size_t end, size_t *pos, struct box *box )
{
    unsigned long long size;

    if (*pos >= end) return 0;
    if (end - *pos < 8) return FMP4_E_FORMAT;
    size = rd32( data + *pos );
    box->type = rd32( data + *pos + 4 );
    box->header = 8;
    if (size == 1)
    {
        if (end - *pos < 16) return FMP4_E_FORMAT;
        size = rd64( data + *pos + 8 );
        box->header = 16;
    }
    else if (size == 0) size = end - *pos;
    if (size < box->header || size > end - *pos) return FMP4_E_FORMAT;
    box->offset = *pos;
    box->size = size;
    *pos += size;
    return 1;
}

/* Find the first child of type TYPE between START and END. */
static int find_box( const unsigned char *data, size_t start, size_t end, unsigned int type, struct box *box )
{
    size_t pos = start;
    int ret;
    while ((ret = next_box( data, end, &pos, box )) > 0) if (box->type == type) return 1;
    return ret;
}

static void make_free( unsigned char *data, const struct box *box )
{
    wr32( data + box->offset + 4, BOX('f','r','e','e') );
}

/*
 * Initialization segments
 */

static int parse_tenc( const unsigned char *data, const struct box *tenc, struct fmp4_track *track )
{
    const unsigned char *p = data + box_payload( tenc );
    size_t size = tenc->size - tenc->header;
    unsigned int version;

    if (size < 24) return FMP4_E_FORMAT;
    version = p[0];
    if (version > 0)
    {
        track->crypt_byte_block = p[5] >> 4;
        track->skip_byte_block = p[5] & 0xf;
    }
    track->is_protected = p[6];
    track->iv_size = p[7];
    memcpy( track->kid, p + 8, 16 );
    if (track->is_protected && !track->iv_size)
    {
        if (size < 25 || !p[24] || p[24] > 16 || size < 25u + p[24]) return FMP4_E_FORMAT;
        track->constant_iv_size = p[24];
        memset( track->constant_iv, 0, sizeof(track->constant_iv) );
        memcpy( track->constant_iv, p + 25, p[24] );
    }
    return FMP4_OK;
}

/* Undo the protection of one sample entry: give it its original format back, free its sinf. */
static int clear_sample_entry( unsigned char *data, const struct box *entry, struct fmp4_track *track )
{
    const unsigned char *payload = data + box_payload( entry );
    size_t payload_size = entry->size - entry->header;
    struct box sinf, frma, schm, schi, tenc;
    size_t children;
    int ret;

    /* the basic format, protected or not */
    if (track->handler == BOX('v','i','d','e') && payload_size >= 28)
    {
        track->width = rd16( payload + 24 );
        track->height = rd16( payload + 26 );
    }
    else if (track->handler == BOX('s','o','u','n') && payload_size >= 28)
    {
        track->channels = rd16( payload + 16 );
        track->sample_size = rd16( payload + 18 );
        track->sample_rate = rd32( payload + 24 ) >> 16;
    }

    switch (entry->type)
    {
    case BOX('e','n','c','v'):
        children = box_payload( entry ) + 78;   /* VisualSampleEntry */
        break;
    case BOX('e','n','c','a'):
    {
        unsigned int version;
        if (entry->size - entry->header < 28) return FMP4_E_FORMAT;
        version = rd16( data + box_payload( entry ) + 8 );  /* QuickTime sound description version */
        children = box_payload( entry ) + 28 + (version == 1 ? 16 : version == 2 ? 36 : 0);
        break;
    }
    default:
        track->format = entry->type;
        return FMP4_OK;
    }
    if (children > box_end( entry )) return FMP4_E_FORMAT;

    if ((ret = find_box( data, children, box_end( entry ), BOX('s','i','n','f'), &sinf )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if ((ret = find_box( data, box_payload( &sinf ), box_end( &sinf ), BOX('f','r','m','a'), &frma )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if (frma.size - frma.header < 4) return FMP4_E_FORMAT;
    track->format = rd32( data + box_payload( &frma ) );

    if ((ret = find_box( data, box_payload( &sinf ), box_end( &sinf ), BOX('s','c','h','m'), &schm )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if (schm.size - schm.header < 12) return FMP4_E_FORMAT;
    track->scheme = rd32( data + box_payload( &schm ) + 4 );

    if ((ret = find_box( data, box_payload( &sinf ), box_end( &sinf ), BOX('s','c','h','i'), &schi )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if ((ret = find_box( data, box_payload( &schi ), box_end( &schi ), BOX('t','e','n','c'), &tenc )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if ((ret = parse_tenc( data, &tenc, track ))) return ret;

    wr32( data + entry->offset + 4, track->format );
    make_free( data, &sinf );
    return FMP4_OK;
}

static int clear_trak( unsigned char *data, const struct box *trak, struct fmp4_track *track )
{
    struct box tkhd, mdia, hdlr, minf, stbl, stsd, entry;
    size_t pos, end;
    unsigned int count;
    int ret;

    if ((ret = find_box( data, box_payload( trak ), box_end( trak ), BOX('t','k','h','d'), &tkhd )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if (tkhd.size - tkhd.header < 24) return FMP4_E_FORMAT;
    track->track_id = rd32( data + box_payload( &tkhd ) + (data[box_payload( &tkhd )] == 1 ? 20 : 12) );

    if ((ret = find_box( data, box_payload( trak ), box_end( trak ), BOX('m','d','i','a'), &mdia )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if ((ret = find_box( data, box_payload( &mdia ), box_end( &mdia ), BOX('h','d','l','r'), &hdlr )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if (hdlr.size - hdlr.header < 12) return FMP4_E_FORMAT;
    track->handler = rd32( data + box_payload( &hdlr ) + 8 );
    if ((ret = find_box( data, box_payload( &mdia ), box_end( &mdia ), BOX('m','i','n','f'), &minf )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if ((ret = find_box( data, box_payload( &minf ), box_end( &minf ), BOX('s','t','b','l'), &stbl )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if ((ret = find_box( data, box_payload( &stbl ), box_end( &stbl ), BOX('s','t','s','d'), &stsd )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if (stsd.size - stsd.header < 8) return FMP4_E_FORMAT;

    count = rd32( data + box_payload( &stsd ) + 4 );
    pos = box_payload( &stsd ) + 8;
    end = box_end( &stsd );
    while (count-- && (ret = next_box( data, end, &pos, &entry )) > 0)
        if ((ret = clear_sample_entry( data, &entry, track ))) return ret;
    return ret < 0 ? ret : FMP4_OK;
}

int fmp4_clear_init( unsigned char *data, size_t size, struct fmp4_track *track )
{
    struct box box, child, trex;
    size_t pos = 0, child_pos;
    int tracks = 0, ret;

    memset( track, 0, sizeof(*track) );
    while ((ret = next_box( data, size, &pos, &box )) > 0)
    {
        if (box.type == BOX('p','s','s','h')) make_free( data, &box );
        if (box.type != BOX('m','o','o','v')) continue;

        child_pos = box_payload( &box );
        while ((ret = next_box( data, box_end( &box ), &child_pos, &child )) > 0)
        {
            if (child.type == BOX('p','s','s','h')) make_free( data, &child );
            else if (child.type == BOX('t','r','a','k') && !tracks++)
            {
                if ((ret = clear_trak( data, &child, track ))) return ret;
            }
        }
        if (ret < 0) return ret;
    }
    if (ret < 0) return ret;
    if (tracks != 1)
    {
        FIXME( "Initialization segment with %d tracks.\n", tracks );
        if (!tracks) return FMP4_E_FORMAT;
    }

    /* The default sample size, used by fragments that give no size. */
    if (find_box( data, 0, size, BOX('m','o','o','v'), &box ) > 0
        && find_box( data, box_payload( &box ), box_end( &box ), BOX('m','v','e','x'), &child ) > 0)
    {
        child_pos = box_payload( &child );
        while (next_box( data, box_end( &child ), &child_pos, &trex ) > 0)
        {
            if (trex.type != BOX('t','r','e','x') || trex.size - trex.header < 24) continue;
            if (rd32( data + box_payload( &trex ) + 4 ) == track->track_id)
                track->default_sample_size = rd32( data + box_payload( &trex ) + 16 );
        }
    }

    TRACE( "track %u, handler %s, format %s, scheme %s, protected %d, pattern %u:%u, IV size %u, constant IV size %u, "
           "%ux%u, %u channels, %u bits, %u Hz.\n",
           track->track_id, debugstr_box( track->handler ), debugstr_box( track->format ),
           debugstr_box( track->scheme ), track->is_protected, track->crypt_byte_block, track->skip_byte_block,
           track->iv_size, track->constant_iv_size, track->width, track->height, track->channels, track->sample_size,
           track->sample_rate );
    return FMP4_OK;
}

struct buffer
{
    unsigned char *data;
    size_t size;
    size_t capacity;
};

static int buffer_append( struct buffer *buffer, const void *data, size_t size )
{
    if (buffer->capacity - buffer->size < size)
    {
        size_t capacity = buffer->capacity * 2 + size;
        unsigned char *new_data;
        if (!(new_data = realloc( buffer->data, capacity ))) return FMP4_E_MEMORY;
        buffer->data = new_data;
        buffer->capacity = capacity;
    }
    memcpy( buffer->data + buffer->size, data, size );
    buffer->size += size;
    return FMP4_OK;
}

/* Start a box; its size is written by end_box. */
static int begin_box( struct buffer *buffer, unsigned int type, size_t *start )
{
    unsigned char header[8];
    *start = buffer->size;
    wr32( header, 0 );
    wr32( header + 4, type );
    return buffer_append( buffer, header, sizeof(header) );
}

static void end_box( struct buffer *buffer, size_t start )
{
    wr32( buffer->data + start, buffer->size - start );
}

int fmp4_merge_inits( const unsigned char *const *inits, const size_t *sizes, unsigned int count,
                      unsigned char **out, size_t *out_size )
{
    struct buffer buffer = {0};
    struct box box, moov, child, mvex;
    unsigned int i, max_track_id = 0;
    size_t moov_start, mvex_start, pos;
    int ret = FMP4_OK, have_mehd = 0;

    *out = NULL;
    *out_size = 0;
    if (!count) return FMP4_E_FORMAT;

    /* ftyp of the first rendition */
    if ((ret = find_box( inits[0], 0, sizes[0], BOX('f','t','y','p'), &box )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if ((ret = buffer_append( &buffer, inits[0] + box.offset, box.size ))) goto done;

    if ((ret = begin_box( &buffer, BOX('m','o','o','v'), &moov_start ))) goto done;

    /* mvhd of the first rendition, then every trak */
    for (i = 0; i < count; i++)
    {
        if ((ret = find_box( inits[i], 0, sizes[i], BOX('m','o','o','v'), &moov )) <= 0) { ret = ret ? ret : FMP4_E_FORMAT; goto done; }
        pos = box_payload( &moov );
        while ((ret = next_box( inits[i], box_end( &moov ), &pos, &child )) > 0)
        {
            if (child.type == BOX('m','v','h','d') && !i)
            {
                if ((ret = buffer_append( &buffer, inits[i] + child.offset, child.size ))) goto done;
            }
            else if (child.type == BOX('t','r','a','k'))
            {
                struct box tkhd;
                unsigned int id;
                if (find_box( inits[i], box_payload( &child ), box_end( &child ), BOX('t','k','h','d'), &tkhd ) <= 0)
                {
                    ret = FMP4_E_FORMAT;
                    goto done;
                }
                id = rd32( inits[i] + box_payload( &tkhd ) + (inits[i][box_payload( &tkhd )] == 1 ? 20 : 12) );
                if (id > max_track_id) max_track_id = id;
                if ((ret = buffer_append( &buffer, inits[i] + child.offset, child.size ))) goto done;
            }
        }
        if (ret < 0) goto done;
    }

    /* mvex: the mehd of the first rendition that has one, and every trex */
    if ((ret = begin_box( &buffer, BOX('m','v','e','x'), &mvex_start ))) goto done;
    for (i = 0; i < count; i++)
    {
        find_box( inits[i], 0, sizes[i], BOX('m','o','o','v'), &moov );
        if (find_box( inits[i], box_payload( &moov ), box_end( &moov ), BOX('m','v','e','x'), &mvex ) <= 0) continue;
        pos = box_payload( &mvex );
        while ((ret = next_box( inits[i], box_end( &mvex ), &pos, &child )) > 0)
        {
            if ((child.type == BOX('m','e','h','d') && !have_mehd++) || child.type == BOX('t','r','e','x'))
                if ((ret = buffer_append( &buffer, inits[i] + child.offset, child.size ))) goto done;
        }
        if (ret < 0) goto done;
    }
    end_box( &buffer, mvex_start );
    end_box( &buffer, moov_start );

    /* next_track_ID, the last field of mvhd */
    if (find_box( buffer.data, 0, buffer.size, BOX('m','o','o','v'), &moov ) > 0
        && find_box( buffer.data, box_payload( &moov ), box_end( &moov ), BOX('m','v','h','d'), &child ) > 0)
        wr32( buffer.data + box_end( &child ) - 4, max_track_id + 1 );

    *out = buffer.data;
    *out_size = buffer.size;
    return FMP4_OK;

done:
    free( buffer.data );
    return ret;
}

/*
 * Media segments
 */

struct sample_encryption
{
    const unsigned char *iv;            /* per-sample IV, or NULL */
    const unsigned char *subsamples;    /* subsample_count entries of (clear u16, protected u32), or NULL */
    unsigned int subsample_count;
};

/* Decrypt a protected range with the 'cbcs' pattern, starting from IV. */
static int decrypt_range( unsigned char *data, size_t size, const unsigned char iv[16], unsigned int crypt, unsigned int skip,
                          fmp4_decrypt_blocks decrypt, void *context )
{
    unsigned char *cipher, *plain;
    size_t pos = 0, blocks = 0, i, j;
    int ret;

    if (size < 16) return FMP4_OK;
    if (!(cipher = malloc( 2 * (size & ~(size_t)15) ))) return FMP4_E_MEMORY;
    plain = cipher + (size & ~(size_t)15);

    /* gather the encrypted blocks */
    while (size - pos >= 16)
    {
        size_t run = (size - pos) / 16;
        if (crypt || skip) run = run < crypt ? run : crypt;
        memcpy( cipher + blocks * 16, data + pos, run * 16 );
        blocks += run;
        pos += run * 16;
        if (crypt || skip) pos += (size - pos < skip * 16) ? size - pos : skip * 16;
    }

    memcpy( plain, cipher, blocks * 16 );
    if ((ret = decrypt( context, plain, blocks * 16 )))
    {
        free( cipher );
        return FMP4_E_DECRYPT;
    }
    for (i = 0; i < blocks; i++)
    {
        const unsigned char *chain = i ? cipher + (i - 1) * 16 : iv;
        for (j = 0; j < 16; j++) plain[i * 16 + j] ^= chain[j];
    }

    /* scatter them back */
    pos = 0;
    blocks = 0;
    while (size - pos >= 16)
    {
        size_t run = (size - pos) / 16;
        if (crypt || skip) run = run < crypt ? run : crypt;
        memcpy( data + pos, plain + blocks * 16, run * 16 );
        blocks += run;
        pos += run * 16;
        if (crypt || skip) pos += (size - pos < skip * 16) ? size - pos : skip * 16;
    }

    free( cipher );
    return FMP4_OK;
}

static int decrypt_sample( unsigned char *sample, size_t size, const struct fmp4_track *track,
                           const struct sample_encryption *encryption, fmp4_decrypt_blocks decrypt, void *context )
{
    unsigned char iv[16] = {0};
    size_t pos = 0;
    unsigned int i;
    int ret;

    if (encryption && encryption->iv) memcpy( iv, encryption->iv, track->iv_size > 16 ? 16 : track->iv_size );
    else memcpy( iv, track->constant_iv, sizeof(iv) );

    if (!encryption || !encryption->subsamples)
        return decrypt_range( sample, size, iv, track->crypt_byte_block, track->skip_byte_block, decrypt, context );

    for (i = 0; i < encryption->subsample_count; i++)
    {
        const unsigned char *entry = encryption->subsamples + i * 6;
        size_t clear = rd16( entry ), protected = rd32( entry + 2 );

        if (clear > size - pos || protected > size - pos - clear) return FMP4_E_FORMAT;
        pos += clear;
        /* 'cbcs' restarts from the IV at each subsample */
        if ((ret = decrypt_range( sample + pos, protected, iv, track->crypt_byte_block, track->skip_byte_block, decrypt, context )))
            return ret;
        pos += protected;
    }
    return FMP4_OK;
}

/* Parse senc: an entry per sample. */
static int parse_senc( const unsigned char *data, const struct box *senc, const struct fmp4_track *track,
                       struct sample_encryption **entries, unsigned int *count )
{
    size_t pos = box_payload( senc ), end = box_end( senc ), entry_size;
    unsigned int flags, i;

    if (end - pos < 8) return FMP4_E_FORMAT;
    flags = rd32( data + pos ) & 0xffffff;
    *count = rd32( data + pos + 4 );
    pos += 8;
    /* With a constant IV and no subsamples, entries are empty: only the count is there. */
    entry_size = track->iv_size + ((flags & 2) ? 2 : 0);
    if ((entry_size && *count > (end - pos) / entry_size) || *count > 1 << 20) return FMP4_E_FORMAT;
    if (!(*entries = calloc( *count ? *count : 1, sizeof(**entries) ))) return FMP4_E_MEMORY;

    for (i = 0; i < *count; i++)
    {
        if (track->iv_size)
        {
            if (end - pos < track->iv_size) return FMP4_E_FORMAT;
            (*entries)[i].iv = data + pos;
            pos += track->iv_size;
        }
        if (flags & 2)
        {
            if (end - pos < 2) return FMP4_E_FORMAT;
            (*entries)[i].subsample_count = rd16( data + pos );
            pos += 2;
            if ((end - pos) / 6 < (*entries)[i].subsample_count) return FMP4_E_FORMAT;
            (*entries)[i].subsamples = data + pos;
            pos += 6 * (size_t)(*entries)[i].subsample_count;
        }
    }
    return FMP4_OK;
}

static int clear_traf( unsigned char *data, size_t size, const struct box *moof, const struct box *traf,
                       const struct fmp4_track *track, int first_traf, size_t *data_end,
                       fmp4_decrypt_blocks decrypt, void *context )
{
    struct sample_encryption *encryption = NULL;
    unsigned int flags, encryption_count = 0, sample_index = 0, default_size;
    size_t pos, base, next = 0;
    struct box tfhd, child;
    int ret, first_trun = 1;

    if ((ret = find_box( data, box_payload( traf ), box_end( traf ), BOX('t','f','h','d'), &tfhd )) <= 0) return ret ? ret : FMP4_E_FORMAT;
    if (tfhd.size - tfhd.header < 8) return FMP4_E_FORMAT;
    pos = box_payload( &tfhd );
    flags = rd32( data + pos ) & 0xffffff;
    if (rd32( data + pos + 4 ) != track->track_id)
    {
        FIXME( "Fragment of track %u in a rendition of track %u.\n", rd32( data + pos + 4 ), track->track_id );
        return FMP4_E_NOTIMPL;
    }
    pos += 8;
    if (flags & 0x1)
    {
        unsigned long long offset;
        if (box_end( &tfhd ) - pos < 8) return FMP4_E_FORMAT;
        offset = rd64( data + pos );
        if (offset > size) return FMP4_E_FORMAT;
        base = offset;  /* relative to the segment, which is the original file */
        pos += 8;
    }
    else if ((flags & 0x20000) || first_traf) base = moof->offset;
    else base = *data_end;
    if (flags & 0x2) pos += 4;  /* sample_description_index */
    if (flags & 0x8) pos += 4;  /* default_sample_duration */
    default_size = track->default_sample_size;
    if (flags & 0x10)
    {
        if (box_end( &tfhd ) - pos < 4) return FMP4_E_FORMAT;
        default_size = rd32( data + pos );
    }

    if (track->scheme && track->is_protected)
    {
        if ((ret = find_box( data, box_payload( traf ), box_end( traf ), BOX('s','e','n','c'), &child )) < 0) return ret;
        if (ret > 0 && (ret = parse_senc( data, &child, track, &encryption, &encryption_count )))
        {
            free( encryption );
            return ret;
        }
        if (!ret && track->iv_size)
        {
            FIXME( "Per-sample IVs outside a senc box are not supported.\n" );
            return FMP4_E_NOTIMPL;
        }
        if (find_box( data, box_payload( traf ), box_end( traf ), BOX('s','b','g','p'), &child ) > 0
            && child.size - child.header >= 8 && rd32( data + box_payload( &child ) + 4 ) == BOX('s','e','i','g'))
            FIXME( "seig sample groups are ignored.\n" );
    }

    pos = box_payload( traf );
    while ((ret = next_box( data, box_end( traf ), &pos, &child )) > 0)
    {
        unsigned int trun_flags, count, i;
        size_t p, end, sample;

        if (child.type == BOX('s','e','n','c') || child.type == BOX('s','a','i','z') || child.type == BOX('s','a','i','o'))
        {
            make_free( data, &child );
            continue;
        }
        if (child.type != BOX('t','r','u','n')) continue;

        p = box_payload( &child );
        end = box_end( &child );
        if (end - p < 8) { ret = FMP4_E_FORMAT; break; }
        trun_flags = rd32( data + p ) & 0xffffff;
        count = rd32( data + p + 4 );
        p += 8;
        sample = first_trun ? base : next;
        if (trun_flags & 0x1)
        {
            int offset;
            if (end - p < 4) { ret = FMP4_E_FORMAT; break; }
            offset = (int)rd32( data + p );
            if ((offset < 0 && (size_t)-offset > base) || base + offset > size) { ret = FMP4_E_FORMAT; break; }
            sample = base + offset;
            p += 4;
        }
        if (trun_flags & 0x4) p += 4;  /* first_sample_flags */
        first_trun = 0;

        for (i = 0; i < count; i++, sample_index++)
        {
            unsigned int sample_size = default_size;
            if (trun_flags & 0x100) p += 4;
            if (trun_flags & 0x200)
            {
                if (end < p + 4) { ret = FMP4_E_FORMAT; break; }
                sample_size = rd32( data + p );
                p += 4;
            }
            if (trun_flags & 0x400) p += 4;
            if (trun_flags & 0x800) p += 4;
            if (p > end || sample_size > size - sample) { ret = FMP4_E_FORMAT; break; }

            if (track->scheme && track->is_protected)
            {
                const struct sample_encryption *e = NULL;
                if (encryption)
                {
                    if (sample_index >= encryption_count) { ret = FMP4_E_FORMAT; break; }
                    e = &encryption[sample_index];
                }
                if ((ret = decrypt_sample( data + sample, sample_size, track, e, decrypt, context ))) break;
            }
            sample += sample_size;
        }
        if (ret < 0) break;
        next = sample;
        *data_end = sample;
    }

    free( encryption );
    return ret < 0 ? ret : FMP4_OK;
}

int fmp4_clear_segment( unsigned char *data, size_t size, const struct fmp4_track *track,
                        fmp4_decrypt_blocks decrypt, void *context )
{
    struct box box, child;
    size_t pos = 0, child_pos, data_end;
    int ret, first_traf;

    if (track->scheme && track->is_protected && track->scheme != BOX('c','b','c','s'))
    {
        FIXME( "Encryption scheme %s is not supported.\n", debugstr_box( track->scheme ) );
        return FMP4_E_NOTIMPL;
    }

    while ((ret = next_box( data, size, &pos, &box )) > 0)
    {
        switch (box.type)
        {
        case BOX('s','t','y','p'):
        case BOX('s','i','d','x'):
        case BOX('s','s','i','x'):
        case BOX('e','m','s','g'):
        case BOX('p','r','f','t'):
            make_free( data, &box );
            break;

        case BOX('m','o','o','f'):
            first_traf = 1;
            data_end = box.offset;
            child_pos = box_payload( &box );
            while ((ret = next_box( data, box_end( &box ), &child_pos, &child )) > 0)
            {
                if (child.type == BOX('p','s','s','h')) make_free( data, &child );
                if (child.type != BOX('t','r','a','f')) continue;
                if ((ret = clear_traf( data, size, &box, &child, track, first_traf, &data_end, decrypt, context ))) return ret;
                first_traf = 0;
            }
            if (ret < 0) return ret;
            break;
        }
    }
    return ret < 0 ? ret : FMP4_OK;
}
