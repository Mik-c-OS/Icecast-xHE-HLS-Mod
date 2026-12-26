/* Icecast
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 *
 * Copyright 2000-2004, Jack Moffitt <jack@xiph.org, 
 *                      Michael Smith <msmith@xiph.org>,
 *                      oddsock <oddsock@xiph.org>,
 *                      Karl Heyes <karl@xiph.org>
 *                      and others (see AUTHORS for details).
 * Copyright 2014,      Philipp "ph3-der-loewe" Schafft <lion@lion.leolix.org>,
 */

/* format_mp3.h
 **
 ** mp3 format plugin
 **
 */
#ifndef __FORMAT_MP3_H__
#define __FORMAT_MP3_H__

#include <stddef.h>
#include "icecasttypes.h"

#define MP3_METADATA_TITLE  "X_ICY_TITLE"
#define MP3_METADATA_ARTIST "X_ICY_ARTIST"
#define MP3_METADATA_URL    "X_ICY_URL"

typedef struct {
    /* These are for inline metadata */
    int inline_metadata_interval;
    int offset;
    int interval;
    char *inline_url;
    int update_metadata;

    refbuf_t *metadata;
    refbuf_t *read_data;
    int read_count;
    mutex_t url_lock;

    unsigned build_metadata_len;
    unsigned build_metadata_offset;
    char build_metadata[4081];

    /* Streaming protocols (classic/hls/dash) and experimental segmenter. */
    unsigned int protocols;
    int protocols_seen;
    int is_aac;
    void *seg;
    int hls_fmp4;               /* HLS/DASH target: fMP4 remux instead of ES segments */
    unsigned char *fmp4_acc;    /* MP3 frame carry buffer for the fMP4 remuxer */
    size_t fmp4_len;
    size_t fmp4_cap;
} mp3_state;

int format_mp3_get_plugin(struct source_tag *src);
int format_mp3_handle_request(client_t *client);
int format_mp3_classic_enabled(source_t *source);

#endif  /* __FORMAT_MP3_H__ */
