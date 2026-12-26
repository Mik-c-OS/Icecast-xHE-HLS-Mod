/* Icecast
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 *
 * format_mp4.c
 *
 * fMP4/CMAF ingest (init segment + moof/mdat fragments) and HLS/DASH
 * presentation.  The source is expected to be a live fragmented MP4 stream
 * as produced by BUTT's AAC, Opus or FLAC encoder:
 *
 *   ftyp + moov + (moof + mdat)*
 *
 * The sample entry in stsd determines the codec string reported in the
 * DASH manifest: mp4a.40.<AOT> for AAC, "Opus" (dOps), "fLaC" (dfLa) and
 * mp4a.6B/mp4a.69 for MPEG audio Layer III (mp4a with esds OTI 0x6B/0x69).
 *
 * Every moof is expected to start with an independent frame.  The fragments
 * are kept in a small per-mount ring and exposed as HLS segments.  The same
 * fragments are also used for the DASH SegmentTimeline.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <igloo/sp.h>
#include <igloo/error.h>

#include "common/thread/thread.h"
#include "common/avl/avl.h"

#include "global.h"
#include "refbuf.h"
#include "source.h"
#include "client.h"
#include "connection.h"
#include "fserve.h"
#include "stats.h"
#include "format.h"
#include "format_mp4.h"
#include "util.h"

#define CATMODULE "format-mp4"

#include "logging.h"

#define MP4_MAX_BOX_SIZE        (64U * 1024U * 1024U)
#define MP4_MAX_INIT_SIZE       (4U * 1024U * 1024U)
#define MP4_SEGMENT_WINDOW      12
#define MP4_DEFAULT_TIMESCALE   48000U
#define MP4_DEFAULT_BITRATE     128000U
/* HLS/DASH are stateless HTTP fetches. A client is counted as an active
 * listener while it keeps fetching media (init/segments) within this window. */
#define MP4_LISTENER_TTL        10
#define MP4_LISTENER_KEY_LEN    160

typedef struct mp4_listener_tag {
    struct mp4_listener_tag *next;
    char key[MP4_LISTENER_KEY_LEN];
    unsigned int last_proto;
    int has_media;
    time_t last_seen;
    time_t last_media;
} mp4_listener_t;

typedef struct mp4_segment_tag {
    struct mp4_segment_tag *next;
    uint64_t seq;
    uint64_t tfdt;
    uint64_t duration_ts;
    double duration;
    int discontinuity;
    unsigned char *data;
    size_t len;
} mp4_segment_t;

typedef struct mp4_state_tag {
    mutex_t lock;

    /* Input bytes not yet consumed by the box parser. */
    unsigned char *input;
    size_t input_len;
    size_t input_cap;

    /* Current init segment (ftyp + moov). */
    unsigned char *init;
    size_t init_len;
    int have_init;

    /* Boxes collected for the next init segment. */
    unsigned char *init_pending;
    size_t init_pending_len;
    size_t init_pending_cap;

    /* Current fragment (moof + mdat). */
    unsigned char *frag;
    size_t frag_len;
    size_t frag_cap;
    int frag_has_moof;
    int frag_has_mdat;
    int frag_has_tfdt;
    uint64_t frag_tfdt;
    uint64_t frag_duration_ts;

    uint32_t track_id;
    uint32_t timescale;
    uint32_t default_sample_duration;
    unsigned int channels;
    unsigned int samplerate;
    unsigned int bitrate;
    int codec_kind;                 /* 0 = AAC (mp4a), 1 = Opus, 2 = FLAC, 3 = MP3 (mp4a) */
    char codec[32];

    /* Protocols allowed for this mount (FORMAT_MP4_PROTOCOL_*). */
    unsigned int protocols;
    char protocol_names[32];

    uint64_t next_seq;
    uint64_t next_tfdt;
    /* Anzahl der Init-Segment-Wechsel (HLS EXT-X-DISCONTINUITY-SEQUENCE). */
    unsigned int discontinuity_seq;
    int pending_discontinuity;
    mp4_segment_t *seg_head;
    mp4_segment_t *seg_tail;
    unsigned int seg_count;

    time_t created_at;

    /* Active HLS/DASH listeners (per IP + User-Agent) and stats publisher. */
    mutex_t listener_lock;
    mp4_listener_t *listeners;
    int listener_running;
    int listener_thread_started;
    thread_type *listener_thread;
    unsigned int published_hls;
    unsigned int published_dash;
    char mount[512];
} mp4_state_t;

static void mp4_free_plugin(format_plugin_t *plugin);
static refbuf_t *mp4_get_buffer(source_t *source);
static int mp4_write_buf_to_client(client_t *client);
static void mp4_write_buf_to_file(source_t *source, refbuf_t *refbuf);
static int mp4_create_client_data(source_t *source, client_t *client);
static void mp4_free_client_data(client_t *client);

static uint16_t mp4_rd16(const unsigned char *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t mp4_rd32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t mp4_rd64(const unsigned char *p)
{
    return ((uint64_t)mp4_rd32(p) << 32) | (uint64_t)mp4_rd32(p + 4);
}

static int mp4_append(unsigned char **buf, size_t *len, size_t *cap,
                      const void *data, size_t n)
{
    size_t need;
    size_t newcap;
    void *tmp;

    if (n > SIZE_MAX - *len)
        return -1;

    need = *len + n;
    if (need > *cap) {
        newcap = *cap ? *cap : 1024;
        while (newcap < need) {
            if (newcap > SIZE_MAX / 2)
                return -1;
            newcap *= 2;
        }
        tmp = realloc(*buf, newcap);
        if (!tmp)
            return -1;
        *buf = tmp;
        *cap = newcap;
    }

    memcpy(*buf + *len, data, n);
    *len = need;
    return 0;
}

static int mp4_box_info(const unsigned char *data, size_t len,
                        size_t *box_size, size_t *header_size, char type[5])
{
    uint64_t size;
    size_t hdr = 8;

    if (len < 8)
        return 0;

    size = mp4_rd32(data);
    memcpy(type, data + 4, 4);
    type[4] = 0;

    if (size == 1) {
        if (len < 16)
            return 0;
        size = mp4_rd64(data + 8);
        hdr = 16;
    } else if (size == 0) {
        /* A box extending to EOF is not usable for a live stream. */
        return -1;
    }

    if (size < hdr || size > MP4_MAX_BOX_SIZE)
        return -1;
    if (size > len)
        return 0;

    *box_size = (size_t)size;
    *header_size = hdr;
    return 1;
}

static int mp4_is_container(const char *type)
{
    return !strcmp(type, "moov") || !strcmp(type, "trak") ||
           !strcmp(type, "mdia") || !strcmp(type, "minf") ||
           !strcmp(type, "stbl") || !strcmp(type, "mvex") ||
           !strcmp(type, "edts") || !strcmp(type, "dinf") ||
           !strcmp(type, "udta") || !strcmp(type, "wave") ||
           !strcmp(type, "meta");
}

static void mp4_parse_mdhd(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    unsigned int version;

    if (size < 24)
        return;

    version = box[8];
    if (version == 0 && size >= 24)
        state->timescale = mp4_rd32(box + 20);
    else if (version == 1 && size >= 36)
        state->timescale = mp4_rd32(box + 28);

    if (state->timescale == 0)
        state->timescale = MP4_DEFAULT_TIMESCALE;
}

static void mp4_parse_trex(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    if (size < 24)
        return;

    if (mp4_rd32(box + 12) != 0)
        state->track_id = mp4_rd32(box + 12);
    if (mp4_rd32(box + 20) != 0)
        state->default_sample_duration = mp4_rd32(box + 20);
}

static void mp4_parse_esds(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    const unsigned char *p;
    const unsigned char *end;
    size_t i;

    (void)state;

    if (size < 13)
        return;

    /* Locate DecoderSpecificInfo (tag 0x05) in the descriptor stream.
     * We only need this to sanity check the codec; the exact codec string
     * for xHE-AAC is fixed by the stream profile below. */
    p = box + 12;
    end = box + size;

    /* MPEG audio Layer III in mp4a: ES_Descriptor (0x03) ->
       DecoderConfigDescriptor (0x04) -> objectTypeIndication 0x6B
       (MPEG-1 audio) or 0x69 (MPEG-2 audio). Such a track has no
       DecoderSpecificInfo; report mp4a.6B / mp4a.69 instead. */
    if (p + 5 <= end && p[0] == 0x03) {
        const unsigned char *q = p + 1;
        int nb = 0;
        while (q < end && (*q & 0x80) && nb < 4) { q++; nb++; }
        if (q < end) {
            q++;
            if (q + 3 <= end) {
                unsigned char flags;
                q += 2; /* ES_ID */
                flags = *q++;
                if (flags & 0x80) q += 2;
                if (flags & 0x40) {
                    if (q < end) {
                        unsigned char ul = *q++;
                        q += ul;
                    }
                }
                if (flags & 0x20) q += 2;
                if (q + 2 <= end && *q == 0x04) {
                    unsigned char oti;
                    q++;
                    while (q < end && (*q & 0x80)) q++;
                    if (q < end) q++; /* last descriptor length byte */
                    if (q < end) {
                        oti = *q;
                        if (oti == 0x6B || oti == 0x69) {
                            state->codec_kind = 3;
                            snprintf(state->codec, sizeof(state->codec), "%s",
                                     oti == 0x69 ? "mp4a.69" : "mp4a.6B");
                            return;
                        }
                    }
                }
            }
        }
    }

    for (i = 0; p + i + 2 < end && i < 96; i++) {
        const unsigned char *q = p + i;
        size_t dlen;
        size_t n;

        if (*q != 0x05)
            continue;

        q++;
        if (q >= end)
            break;
        /* Descriptor lengths use 1-4 bytes of 7-bit groups (high bit = continuation). */
        dlen = 0;
        {
            int nb = 0;
            while (q < end && (*q & 0x80) && nb < 4) {
                dlen = (dlen << 7) | (size_t)(*q & 0x7f);
                q++;
                nb++;
            }
            if (q >= end || nb >= 4)
                break;
            dlen = (dlen << 7) | (size_t)*q++;
        }
        if (q + dlen > end || dlen < 2)
            break;

        n = (size_t)(q - box);
        (void)n;
        /* Derive the codec string (mp4a.40.<AOT>) from the first bytes of
         * the AudioSpecificConfig: 5-bit audioObjectType, with the 6-bit
         * escape value 31 for object types >= 32 (xHE-AAC = 42). */
        {
            int aot = 0;
            if (dlen >= 1) {
                aot = q[0] >> 3;
                if (aot == 31 && dlen >= 2)
                    aot = 32 + (((q[0] & 0x07) << 3) | (q[1] >> 5));
            }
            if (aot > 0 && aot < 96)
                snprintf(state->codec, sizeof(state->codec), "mp4a.40.%d", aot);
            else
                snprintf(state->codec, sizeof(state->codec), "mp4a.40.42");
        }
        return;
    }
}

static void mp4_parse_mp4a(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    size_t child;

    if (size < 36)
        return;

    state->channels = mp4_rd16(box + 24);
    state->samplerate = mp4_rd32(box + 32) >> 16;

    child = 36;
    while (child + 8 <= size) {
        size_t sz;
        size_t hdr;
        char type[5];
        int ret;

        ret = mp4_box_info(box + child, size - child, &sz, &hdr, type);
        if (ret <= 0)
            break;
        if (!strcmp(type, "esds"))
            mp4_parse_esds(state, box + child, sz);
        child += sz;
    }
}

static void mp4_parse_dops(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    if (size < 10)
        return;
    /* version(1), OutputChannelCount(1), PreSkip(2), InputSampleRate(4),
       OutputGain(2), ChannelMappingFamily(1) */
    if (box[9] > 0)
        state->channels = box[9];
    state->samplerate = 48000;
    state->codec_kind = 1;
    snprintf(state->codec, sizeof(state->codec), "Opus");
}

static void mp4_parse_opus(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    size_t child;
    unsigned int channels;

    if (size < 36)
        return;

    channels = mp4_rd16(box + 24);
    if (channels > 0)
        state->channels = channels;
    state->samplerate = 48000;
    state->codec_kind = 1;
    snprintf(state->codec, sizeof(state->codec), "Opus");

    child = 36;
    while (child + 8 <= size) {
        size_t sz;
        size_t hdr;
        char type[5];
        int ret;

        ret = mp4_box_info(box + child, size - child, &sz, &hdr, type);
        if (ret <= 0)
            break;
        if (!strcmp(type, "dOps"))
            mp4_parse_dops(state, box + child, sz);
        child += sz;
    }
}

static void mp4_parse_dfla(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    size_t off;

    /* FullBox header (4 bytes) followed by FLAC metadata blocks; the first
       STREAMINFO block holds sample rate, channels and bit depth. */
    state->codec_kind = 2;
    snprintf(state->codec, sizeof(state->codec), "fLaC");

    off = 12;
    while (off + 4 <= size) {
        const unsigned char *si;
        unsigned int hdr = box[off];
        uint32_t blen = ((uint32_t)box[off + 1] << 16) |
                        ((uint32_t)box[off + 2] << 8) |
                        (uint32_t)box[off + 3];
        int last = hdr & 0x80;
        int btype = hdr & 0x7f;

        if (btype == 0 && blen >= 34 && off + 4 + 34 <= size) {
            unsigned int sr;
            unsigned int ch;
            si = box + off + 4;
            sr = ((uint32_t)si[10] << 12) | ((uint32_t)si[11] << 4) |
                 ((uint32_t)si[12] >> 4);
            ch = (unsigned int)(((si[12] >> 1) & 0x07) + 1);
            if (sr > 0)
                state->samplerate = sr;
            if (ch > 0)
                state->channels = ch;
            break;
        }
        if (last)
            break;
        if (blen > size)
            break;
        off += 4 + blen;
    }
}

static void mp4_parse_flac(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    size_t child;
    unsigned int channels;
    unsigned int samplerate;

    if (size < 36)
        return;

    channels = mp4_rd16(box + 24);
    samplerate = mp4_rd32(box + 32) >> 16;
    if (channels > 0)
        state->channels = channels;
    if (samplerate > 0)
        state->samplerate = samplerate;
    state->codec_kind = 2;
    snprintf(state->codec, sizeof(state->codec), "fLaC");

    child = 36;
    while (child + 8 <= size) {
        size_t sz;
        size_t hdr;
        char type[5];
        int ret;

        ret = mp4_box_info(box + child, size - child, &sz, &hdr, type);
        if (ret <= 0)
            break;
        if (!strcmp(type, "dfLa"))
            mp4_parse_dfla(state, box + child, sz);
        child += sz;
    }
}

static void mp4_parse_stsd(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    size_t off = 16;

    if (size < 16)
        return;

    while (off + 8 <= size) {
        size_t sz;
        size_t hdr;
        char type[5];
        int ret;

        ret = mp4_box_info(box + off, size - off, &sz, &hdr, type);
        if (ret <= 0)
            break;
        if (!strcmp(type, "mp4a"))
            mp4_parse_mp4a(state, box + off, sz);
        else if (!strcmp(type, "Opus"))
            mp4_parse_opus(state, box + off, sz);
        else if (!strcmp(type, "fLaC"))
            mp4_parse_flac(state, box + off, sz);
        off += sz;
    }
}

static void mp4_walk_moov(mp4_state_t *state, const unsigned char *data,
                          size_t len, int depth)
{
    size_t off = 0;

    if (depth > 8)
        return;

    while (off + 8 <= len) {
        size_t sz;
        size_t hdr;
        char type[5];
        int ret;
        const unsigned char *box = data + off;

        ret = mp4_box_info(box, len - off, &sz, &hdr, type);
        if (ret <= 0)
            break;

        if (!strcmp(type, "mdhd"))
            mp4_parse_mdhd(state, box, sz);
        else if (!strcmp(type, "stsd"))
            mp4_parse_stsd(state, box, sz);
        else if (!strcmp(type, "trex"))
            mp4_parse_trex(state, box, sz);
        else if (!strcmp(type, "esds"))
            mp4_parse_esds(state, box, sz);

        if (mp4_is_container(type) && sz > hdr) {
            size_t skip = hdr;
            if (!strcmp(type, "meta") && sz >= 12)
                skip += 4;
            if (skip < sz)
                mp4_walk_moov(state, box + skip, sz - skip, depth + 1);
        }

        off += sz;
    }
}

static void mp4_parse_moov(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    if (size < 8)
        return;
    mp4_walk_moov(state, box + 8, size - 8, 0);
    if (state->timescale == 0)
        state->timescale = MP4_DEFAULT_TIMESCALE;
}

static void mp4_parse_tfhd(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    uint32_t flags;
    size_t off = 16;

    if (size < 16)
        return;

    flags = mp4_rd32(box + 8) & 0x00ffffff;
    state->track_id = mp4_rd32(box + 12);

    if (flags & 0x000001)
        off += 8;
    if (flags & 0x000002)
        off += 4;
    if (flags & 0x000008) {
        if (off + 4 <= size)
            state->default_sample_duration = mp4_rd32(box + off);
    }
}

static void mp4_parse_tfdt(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    unsigned int version;

    if (size < 16)
        return;

    version = box[8];
    if (version == 1 && size >= 20) {
        state->frag_tfdt = mp4_rd64(box + 12);
        state->frag_has_tfdt = 1;
    } else {
        state->frag_tfdt = mp4_rd32(box + 12);
        state->frag_has_tfdt = 1;
    }
}

static void mp4_parse_trun(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    uint32_t flags;
    uint32_t count;
    uint64_t duration = 0;
    size_t off = 16;
    uint32_t i;
    int have_duration = 0;

    if (size < 16)
        return;

    flags = mp4_rd32(box + 8) & 0x00ffffff;
    count = mp4_rd32(box + 12);

    if (flags & 0x000001)
        off += 4;
    if (flags & 0x000004)
        off += 4;

    for (i = 0; i < count; i++) {
        if (flags & 0x000100) {
            if (off + 4 > size)
                break;
            duration += mp4_rd32(box + off);
            off += 4;
            have_duration = 1;
        } else if (state->default_sample_duration) {
            duration += state->default_sample_duration;
        }
        if (flags & 0x000200)
            off += 4;
        if (flags & 0x000400)
            off += 4;
        if (flags & 0x000800)
            off += 4;
    }

    if (!have_duration && state->default_sample_duration)
        duration = (uint64_t)count * state->default_sample_duration;
    if (duration == 0 && count > 0)
        duration = (uint64_t)count * 2048;

    state->frag_duration_ts = duration;
}

static void mp4_parse_traf(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    size_t off = 8;

    while (off + 8 <= size) {
        size_t sz;
        size_t hdr;
        char type[5];
        int ret;

        ret = mp4_box_info(box + off, size - off, &sz, &hdr, type);
        if (ret <= 0)
            break;

        if (!strcmp(type, "tfhd"))
            mp4_parse_tfhd(state, box + off, sz);
        else if (!strcmp(type, "tfdt"))
            mp4_parse_tfdt(state, box + off, sz);
        else if (!strcmp(type, "trun"))
            mp4_parse_trun(state, box + off, sz);

        off += sz;
    }
}

static void mp4_parse_moof(mp4_state_t *state, const unsigned char *box,
                           size_t size)
{
    size_t off = 8;

    state->frag_has_tfdt = 0;
    state->frag_tfdt = 0;
    state->frag_duration_ts = 0;

    while (off + 8 <= size) {
        size_t sz;
        size_t hdr;
        char type[5];
        int ret;

        ret = mp4_box_info(box + off, size - off, &sz, &hdr, type);
        if (ret <= 0)
            break;

        if (!strcmp(type, "traf"))
            mp4_parse_traf(state, box + off, sz);

        off += sz;
    }
}

static void mp4_clear_segments(mp4_state_t *state)
{
    while (state->seg_head) {
        mp4_segment_t *seg = state->seg_head;
        state->seg_head = seg->next;
        free(seg->data);
        free(seg);
    }
    state->seg_tail = NULL;
    state->seg_count = 0;
}

static int mp4_add_segment(mp4_state_t *state, const unsigned char *data,
                           size_t len)
{
    mp4_segment_t *seg;
    uint64_t duration_ts;

    seg = calloc(1, sizeof(*seg));
    if (!seg)
        return -1;

    seg->data = malloc(len);
    if (!seg->data) {
        free(seg);
        return -1;
    }
    memcpy(seg->data, data, len);
    seg->len = len;
    seg->seq = state->next_seq++;

    duration_ts = state->frag_duration_ts;
    if (duration_ts == 0)
        duration_ts = (uint64_t)(state->timescale ? state->timescale
                                                  : MP4_DEFAULT_TIMESCALE) * 2;

    if (state->frag_has_tfdt) {
        seg->tfdt = state->frag_tfdt;
    } else {
        seg->tfdt = state->next_tfdt;
    }
    seg->duration_ts = duration_ts;
    seg->duration = (double)duration_ts /
                    (double)(state->timescale ? state->timescale
                                              : MP4_DEFAULT_TIMESCALE);
    seg->discontinuity = state->pending_discontinuity;
    state->pending_discontinuity = 0;
    state->next_tfdt = seg->tfdt + duration_ts;

    if (state->seg_tail)
        state->seg_tail->next = seg;
    else
        state->seg_head = seg;
    state->seg_tail = seg;
    state->seg_count++;

    while (state->seg_count > MP4_SEGMENT_WINDOW) {
        mp4_segment_t *old = state->seg_head;
        state->seg_head = old->next;
        free(old->data);
        free(old);
        state->seg_count--;
    }

    return 0;
}

static refbuf_t *mp4_refbuf_from_data(const unsigned char *data, size_t len,
                                      int sync_point)
{
    refbuf_t *refbuf;

    if (len > UINT32_MAX)
        return NULL;

    refbuf = refbuf_new((unsigned int)len);
    if (!refbuf)
        return NULL;
    memcpy(refbuf->data, data, len);
    refbuf->len = (unsigned int)len;
    refbuf->sync_point = sync_point;
    return refbuf;
}

/* Consume the next complete unit from the input buffer.
 * Returns 1 if a refbuf was produced, 0 if more input is needed, -1 on error.
 */
static int mp4_parse_next(mp4_state_t *state, refbuf_t **out)
{
    *out = NULL;

    while (state->input_len >= 8) {
        size_t size;
        size_t hdr;
        char type[5];
        int ret;
        const unsigned char *box = state->input;

        ret = mp4_box_info(box, state->input_len, &size, &hdr, type);
        if (ret < 0) {
            ICECAST_LOG_ERROR("Invalid fMP4 box in stream");
            return -1;
        }
        if (ret == 0)
            return 0;

        if (!strcmp(type, "ftyp") || !strcmp(type, "moov")) {
            if (!strcmp(type, "ftyp") && state->have_init)
                state->init_pending_len = 0;

            if (mp4_append(&state->init_pending, &state->init_pending_len,
                           &state->init_pending_cap, box, size) < 0)
                return -1;

            if (!strcmp(type, "moov")) {
                int first_init = !state->have_init;
                mp4_parse_moov(state, box, size);

                if (state->have_init) {
                    mp4_clear_segments(state);
                    state->discontinuity_seq++;
                    state->pending_discontinuity = 1;
                }

                free(state->init);
                state->init = state->init_pending;
                state->init_len = state->init_pending_len;
                state->init_pending = NULL;
                state->init_pending_len = 0;
                state->init_pending_cap = 0;
                state->have_init = 1;
                if (first_init)
                    stats_event(state->mount, "mp4_ready", "1");

                memmove(state->input, state->input + size,
                        state->input_len - size);
                state->input_len -= size;
                continue;
            }

            memmove(state->input, state->input + size, state->input_len - size);
            state->input_len -= size;
            continue;
        }

        if (!strcmp(type, "moof")) {
            if (!state->have_init) {
                memmove(state->input, state->input + size,
                        state->input_len - size);
                state->input_len -= size;
                continue;
            }

            if (state->frag_has_moof) {
                state->frag_len = 0;
                state->frag_has_moof = 0;
                state->frag_has_mdat = 0;
            }

            if (mp4_append(&state->frag, &state->frag_len, &state->frag_cap,
                           box, size) < 0)
                return -1;
            mp4_parse_moof(state, box, size);
            state->frag_has_moof = 1;
            state->frag_has_mdat = 0;

            memmove(state->input, state->input + size, state->input_len - size);
            state->input_len -= size;
            continue;
        }

        if (!strcmp(type, "mdat")) {
            if (state->frag_has_moof && !state->frag_has_mdat) {
                if (mp4_append(&state->frag, &state->frag_len, &state->frag_cap,
                               box, size) < 0)
                    return -1;
                state->frag_has_mdat = 1;

                if (mp4_add_segment(state, state->frag, state->frag_len) < 0)
                    return -1;

                *out = mp4_refbuf_from_data(state->frag, state->frag_len, 1);
                if (!*out)
                    return -1;

                state->frag_len = 0;
                state->frag_has_moof = 0;
                state->frag_has_mdat = 0;

                memmove(state->input, state->input + size,
                        state->input_len - size);
                state->input_len -= size;
                return 1;
            }

            memmove(state->input, state->input + size, state->input_len - size);
            state->input_len -= size;
            continue;
        }

        /* Other top-level boxes (styp, sidx, emsg, free, ...) are not needed
         * for the HLS/DASH output.  Drop them. */
        memmove(state->input, state->input + size, state->input_len - size);
        state->input_len -= size;
    }

    return 0;
}

static int mp4_token_eq(const char *s, size_t len, const char *lit)
{
    size_t i;

    if (strlen(lit) != len)
        return 0;
    for (i = 0; i < len; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i]))
            return 0;
    }
    return 1;
}

static unsigned int mp4_parse_protocols(const char *value, char *names,
                                        size_t names_len)
{
    unsigned int protocols = 0;
    const char *p = value;
    size_t nlen = 0;

    if (names && names_len)
        names[0] = '\0';

    if (!value || !*value) {
        if (names && names_len)
            snprintf(names, names_len, "classic,hls,dash");
        return FORMAT_MP4_PROTOCOL_ALL;
    }

    while (p && *p) {
        const char *start;
        size_t len;

        while (*p == ',' || *p == ' ' || *p == '\t')
            p++;
        start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t')
            p++;
        len = (size_t)(p - start);
        if (len == 0)
            continue;

        if (mp4_token_eq(start, len, "all")) {
            protocols |= FORMAT_MP4_PROTOCOL_ALL;
        } else if (mp4_token_eq(start, len, "classic")) {
            protocols |= FORMAT_MP4_PROTOCOL_CLASSIC;
        } else if (mp4_token_eq(start, len, "hls")) {
            protocols |= FORMAT_MP4_PROTOCOL_HLS;
        } else if (mp4_token_eq(start, len, "dash")) {
            protocols |= FORMAT_MP4_PROTOCOL_DASH;
        }
    }

    if (protocols == 0)
        protocols = FORMAT_MP4_PROTOCOL_ALL;

    if (names && names_len) {
        if (protocols & FORMAT_MP4_PROTOCOL_CLASSIC)
            nlen += (size_t)snprintf(names + nlen, names_len - nlen, "%sclassic",
                                     nlen ? "," : "");
        if ((protocols & FORMAT_MP4_PROTOCOL_HLS) && nlen < names_len)
            nlen += (size_t)snprintf(names + nlen, names_len - nlen, "%shls",
                                     nlen ? "," : "");
        if ((protocols & FORMAT_MP4_PROTOCOL_DASH) && nlen < names_len)
            nlen += (size_t)snprintf(names + nlen, names_len - nlen, "%sdash",
                                     nlen ? "," : "");
    }

    return protocols;
}

static unsigned int mp4_ua_hash(const char *value)
{
    unsigned int hash = 2166136261u;

    if (!value)
        value = "";
    while (*value) {
        hash ^= (unsigned char)*value++;
        hash *= 16777619u;
    }
    return hash;
}

static void mp4_listener_prune_locked(mp4_state_t *state, time_t now)
{
    mp4_listener_t **pp = &state->listeners;

    while (*pp) {
        mp4_listener_t *entry = *pp;
        if (now - entry->last_seen > MP4_LISTENER_TTL) {
            *pp = entry->next;
            free(entry);
        } else {
            pp = &entry->next;
        }
    }
}

/* Must be called without holding listener_lock. */
static void mp4_listener_publish(mp4_state_t *state, int expire)
{
    unsigned int hls = 0;
    unsigned int dash = 0;
    unsigned int changed = 0;
    time_t now = time(NULL);
    mp4_listener_t *entry;

    thread_mutex_lock(&state->listener_lock);
    if (expire)
        mp4_listener_prune_locked(state, now);
    for (entry = state->listeners; entry; entry = entry->next) {
        if (!entry->has_media || now - entry->last_media > MP4_LISTENER_TTL)
            continue;
        if (entry->last_proto == FORMAT_MP4_PROTOCOL_DASH)
            dash++;
        else
            hls++;
    }
    if (hls != state->published_hls || dash != state->published_dash) {
        state->published_hls = hls;
        state->published_dash = dash;
        changed = 1;
    }
    thread_mutex_unlock(&state->listener_lock);

    if (changed) {
        stats_event_args(state->mount, "hls_listeners", "%u", hls);
        stats_event_args(state->mount, "dash_listeners", "%u", dash);
    }
}

static void mp4_listener_track(mp4_state_t *state, client_t *client,
                               unsigned int proto, int media)
{
    const char *ip = "-";
    const char *ua = NULL;
    char key[MP4_LISTENER_KEY_LEN];
    time_t now = time(NULL);
    mp4_listener_t *entry;

    if (client && client->con && client->con->ip)
        ip = client->con->ip;
    if (client && client->parser)
        ua = httpp_getvar(client->parser, "user-agent");
    snprintf(key, sizeof(key), "%s|%08x", ip, mp4_ua_hash(ua));

    thread_mutex_lock(&state->listener_lock);
    for (entry = state->listeners; entry; entry = entry->next) {
        if (!strcmp(entry->key, key))
            break;
    }
    if (!entry) {
        mp4_listener_prune_locked(state, now);
        entry = calloc(1, sizeof(*entry));
        if (!entry) {
            thread_mutex_unlock(&state->listener_lock);
            return;
        }
        snprintf(entry->key, sizeof(entry->key), "%s", key);
        entry->next = state->listeners;
        state->listeners = entry;
    }
    entry->last_seen = now;
    if (proto & (FORMAT_MP4_PROTOCOL_HLS | FORMAT_MP4_PROTOCOL_DASH))
        entry->last_proto = (proto & FORMAT_MP4_PROTOCOL_DASH)
                            ? FORMAT_MP4_PROTOCOL_DASH
                            : FORMAT_MP4_PROTOCOL_HLS;
    if (media) {
        entry->has_media = 1;
        entry->last_media = now;
        if (entry->last_proto == 0)
            entry->last_proto = FORMAT_MP4_PROTOCOL_HLS;
    }
    thread_mutex_unlock(&state->listener_lock);

    mp4_listener_publish(state, 0);
}

static void *mp4_listener_thread(void *arg)
{
    mp4_state_t *state = (mp4_state_t *)arg;

    while (1) {
        int running;

        thread_sleep(1000000);
        thread_mutex_lock(&state->listener_lock);
        running = state->listener_running;
        thread_mutex_unlock(&state->listener_lock);
        if (!running)
            break;
        mp4_listener_publish(state, 1);
    }
    return NULL;
}

int format_mp4_get_plugin(source_t *source)
{
    mp4_state_t *state;
    format_plugin_t *plugin;
    const char *contenttype;
    const char *bitrate;
    const char *protocols_hdr;

    state = calloc(1, sizeof(*state));
    plugin = calloc(1, sizeof(*plugin));
    if (!state || !plugin) {
        free(state);
        free(plugin);
        return -1;
    }

    thread_mutex_create(&state->lock);
    thread_mutex_create(&state->listener_lock);
    if (source->mount)
        snprintf(state->mount, sizeof(state->mount), "%s", source->mount);
    state->timescale = MP4_DEFAULT_TIMESCALE;
    state->samplerate = 48000;
    state->channels = 2;
    state->bitrate = MP4_DEFAULT_BITRATE;
    state->next_seq = 1;
    state->next_tfdt = 0;
    state->created_at = time(NULL);
    snprintf(state->codec, sizeof(state->codec), "mp4a.40.42");

    bitrate = httpp_getvar(source->parser, "ice-bitrate");
    if (bitrate) {
        long value = strtol(bitrate, NULL, 10);
        if (value > 0)
            state->bitrate = (unsigned int)value * 1000U;
    }

    protocols_hdr = httpp_getvar(source->parser, "ice-protocols");
    state->protocols = mp4_parse_protocols(protocols_hdr, state->protocol_names,
                                           sizeof(state->protocol_names));

    contenttype = httpp_getvar(source->parser, "content-type");
    if (!contenttype)
        contenttype = "audio/mp4";

    plugin->type = FORMAT_TYPE_MP4;
    plugin->get_buffer = mp4_get_buffer;
    plugin->write_buf_to_client = mp4_write_buf_to_client;
    plugin->write_buf_to_file = mp4_write_buf_to_file;
    plugin->create_client_data = mp4_create_client_data;
    plugin->free_plugin = mp4_free_plugin;

    if (igloo_sp_replace(contenttype, &(plugin->contenttype), igloo_instance) !=
        igloo_ERROR_NONE) {
        ICECAST_LOG_ERROR("Cannot set content type for fMP4 source %#H",
                          source->mount);
        thread_mutex_destroy(&state->lock);
        thread_mutex_destroy(&state->listener_lock);
        free(state);
        free(plugin);
        return -1;
    }

    plugin->_state = state;
    vorbis_comment_init(&plugin->vc);
    source->format = plugin;

    stats_event(state->mount, "mp4_protocols", state->protocol_names);
    stats_event(state->mount, "mp4_ready", "0");
    stats_event(state->mount, "hls_listeners", "0");
    stats_event(state->mount, "dash_listeners", "0");
    state->listener_running = 1;
    state->listener_thread = thread_create("fMP4 Listener Stats",
                                           mp4_listener_thread, state,
                                           THREAD_ATTACHED);
    state->listener_thread_started = 1;

    ICECAST_LOG_INFO("fMP4 source initialized at %#H (protocols: %s)",
                     source->mount, state->protocol_names);
    return 0;
}

int format_mp4_classic_enabled(source_t *source)
{
    mp4_state_t *state;

    if (!source || !source->format || source->format->type != FORMAT_TYPE_MP4 ||
        !source->format->_state)
        return 1;
    state = source->format->_state;
    return (state->protocols & FORMAT_MP4_PROTOCOL_CLASSIC) != 0;
}

static void mp4_free_plugin(format_plugin_t *plugin)
{
    mp4_state_t *state = plugin->_state;

    if (state) {
        mp4_listener_t *entry;
        if (state->listener_thread_started) {
            thread_mutex_lock(&state->listener_lock);
            state->listener_running = 0;
            thread_mutex_unlock(&state->listener_lock);
            thread_join(state->listener_thread);
            state->listener_thread_started = 0;
        }
        entry = state->listeners;
        while (entry) {
            mp4_listener_t *next = entry->next;
            free(entry);
            entry = next;
        }
        state->listeners = NULL;
        thread_mutex_destroy(&state->listener_lock);
        mp4_clear_segments(state);
        free(state->input);
        free(state->init);
        free(state->init_pending);
        free(state->frag);
        thread_mutex_destroy(&state->lock);
        free(state);
    }
    vorbis_comment_clear(&plugin->vc);
    free(plugin);
}

static refbuf_t *mp4_get_buffer(source_t *source)
{
    mp4_state_t *state = source->format->_state;
    refbuf_t *refbuf = NULL;
    unsigned char buf[16384];
    ssize_t bytes;
    int ret;

    while (1) {
        thread_mutex_lock(&state->lock);
        ret = mp4_parse_next(state, &refbuf);
        thread_mutex_unlock(&state->lock);

        if (ret < 0) {
            source->running = 0;
            return NULL;
        }
        if (ret > 0)
            return refbuf;

        bytes = client_body_read(source->client, (char *)buf, sizeof(buf));
        if (bytes <= 0)
            return NULL;

        source->format->read_bytes += (uint64_t)bytes;

        thread_mutex_lock(&state->lock);
        ret = mp4_append(&state->input, &state->input_len, &state->input_cap,
                         buf, (size_t)bytes);
        thread_mutex_unlock(&state->lock);

        if (ret < 0) {
            source->running = 0;
            return NULL;
        }
    }
}

static int mp4_write_buf_to_client(client_t *client)
{
    return format_generic_write_to_client(client);
}

static void mp4_write_buf_to_file(source_t *source, refbuf_t *refbuf)
{
    source_write_dumpfile(source, refbuf->data, refbuf->len);
}

static int mp4_create_client_data(source_t *source, client_t *client)
{
    mp4_state_t *state = source->format->_state;
    unsigned char *data;
    size_t header_len;
    size_t total;

    thread_mutex_lock(&state->lock);
    if (!state->have_init || !state->init_len) {
        thread_mutex_unlock(&state->lock);
        return -1;
    }

    header_len = client->refbuf->len;
    total = header_len + state->init_len;
    data = realloc(client->refbuf->data, total);
    if (!data) {
        thread_mutex_unlock(&state->lock);
        return -1;
    }
    client->refbuf->data = (char *)data;
    memcpy(client->refbuf->data + header_len, state->init, state->init_len);
    client->refbuf->len = (unsigned int)total;
    client->free_client_data = mp4_free_client_data;

    thread_mutex_unlock(&state->lock);
    return 0;
}

static void mp4_free_client_data(client_t *client)
{
    free(client->format_data);
    client->format_data = NULL;
}

static int mp4_appendf(char **buf, size_t *len, size_t cap, const char *fmt,
                       ...)
{
    va_list ap;
    int n;

    if (*len >= cap)
        return -1;

    va_start(ap, fmt);
    n = vsnprintf(*buf + *len, cap - *len, fmt, ap);
    va_end(ap);

    if (n < 0 || (size_t)n >= cap - *len)
        return -1;

    *len += (size_t)n;
    return 0;
}

static char *mp4_build_hls(mp4_state_t *state, size_t *out_len)
{
    const size_t cap = 8192 + MP4_SEGMENT_WINDOW * 160;
    char *body = malloc(cap);
    size_t len = 0;
    unsigned int target = 2;
    mp4_segment_t *seg;
    double max_duration = 0.0;

    if (!body)
        return NULL;

    for (seg = state->seg_head; seg; seg = seg->next) {
        if (seg->duration > max_duration)
            max_duration = seg->duration;
    }
    if (max_duration > 0.0)
        target = (unsigned int)(max_duration + 0.999);
    if (target < 1)
        target = 1;

    if (mp4_appendf(&body, &len, cap, "#EXTM3U\n") < 0 ||
        mp4_appendf(&body, &len, cap, "#EXT-X-VERSION:7\n") < 0 ||
        mp4_appendf(&body, &len, cap, "#EXT-X-TARGETDURATION:%u\n", target) < 0 ||
        mp4_appendf(&body, &len, cap, "#EXT-X-MEDIA-SEQUENCE:%llu\n",
                    (unsigned long long)(state->seg_head ? state->seg_head->seq
                                                         : state->next_seq)) < 0) {
        free(body);
        return NULL;
    }
    /* Der erste ggf. markierte Abschnitt traegt #EXT-X-DISCONTINUITY. Die
       Sequenznummer davor entspricht den bereits abgeschlossenen Wechseln. */
    if (state->discontinuity_seq > 1) {
        if (mp4_appendf(&body, &len, cap, "#EXT-X-DISCONTINUITY-SEQUENCE:%u\n",
                        state->discontinuity_seq - 1) < 0) {
            free(body);
            return NULL;
        }
    }
    if (mp4_appendf(&body, &len, cap, "#EXT-X-INDEPENDENT-SEGMENTS\n") < 0 ||
        mp4_appendf(&body, &len, cap, "#EXT-X-MAP:URI=\"init.mp4\"\n") < 0) {
        free(body);
        return NULL;
    }

    for (seg = state->seg_head; seg; seg = seg->next) {
        if (seg->discontinuity &&
            mp4_appendf(&body, &len, cap, "#EXT-X-DISCONTINUITY\n") < 0) {
            free(body);
            return NULL;
        }
        if (mp4_appendf(&body, &len, cap, "#EXTINF:%.3f,\n", seg->duration) < 0 ||
            mp4_appendf(&body, &len, cap, "seg-%llu.m4s\n",
                        (unsigned long long)seg->seq) < 0) {
            free(body);
            return NULL;
        }
    }

    *out_len = len;
    return body;
}

static char *mp4_build_master(mp4_state_t *state, size_t *out_len)
{
    const size_t cap = 1024;
    char *body = malloc(cap);
    size_t len = 0;

    if (!body)
        return NULL;

    if (mp4_appendf(&body, &len, cap,
                    "#EXTM3U\n"
                    "#EXT-X-VERSION:7\n"
                    "#EXT-X-INDEPENDENT-SEGMENTS\n"
                    "#EXT-X-STREAM-INF:BANDWIDTH=%u,CODECS=\"%s\"\n"
                    "hls.m3u8\n",
                    state->bitrate, state->codec) < 0) {
        free(body);
        return NULL;
    }

    *out_len = len;
    return body;
}

static void mp4_iso8601(time_t value, char *buf, size_t len)
{
    struct tm result;
#ifdef _WIN32
    struct tm *tmp = gmtime(&value);
    if (tmp)
        result = *tmp;
    else
        memset(&result, 0, sizeof(result));
#else
    if (!gmtime_r(&value, &result))
        memset(&result, 0, sizeof(result));
#endif
    strftime(buf, len, "%Y-%m-%dT%H:%M:%SZ", &result);
}

static char *mp4_build_dash(mp4_state_t *state, size_t *out_len)
{
    const size_t cap = 8192 + MP4_SEGMENT_WINDOW * 192;
    char *body = malloc(cap);
    size_t len = 0;
    char available[64];
    char published[64];
    mp4_segment_t *seg;
    uint32_t timescale = state->timescale ? state->timescale : MP4_DEFAULT_TIMESCALE;
    unsigned int channels = state->channels ? state->channels : 2;

    if (!body)
        return NULL;

    mp4_iso8601(state->created_at, available, sizeof(available));
    mp4_iso8601(time(NULL), published, sizeof(published));

    if (mp4_appendf(&body, &len, cap,
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" "
                    "profiles=\"urn:mpeg:dash:profile:isoff-live:2011\" "
                    "type=\"dynamic\" minimumUpdatePeriod=\"PT2S\" "
                    "availabilityStartTime=\"%s\" publishTime=\"%s\" "
                    "timeShiftBufferDepth=\"PT30S\" suggestedPresentationDelay=\"PT6S\" "
                    "minBufferTime=\"PT2S\">\n"
                    "<Period id=\"p0\" start=\"PT0S\">\n"
                    "<AdaptationSet mimeType=\"audio/mp4\" contentType=\"audio\" "
                    "segmentAlignment=\"true\" subsegmentAlignment=\"true\" "
                    "startWithSAP=\"1\" subsegmentStartsWithSAP=\"1\" "
                    "codecs=\"%s\" audioSamplingRate=\"%u\">\n"
                    "<Representation id=\"audio\" bandwidth=\"%u\" codecs=\"%s\" "
                    "audioSamplingRate=\"%u\">\n"
                    "<AudioChannelConfiguration schemeIdUri=\"urn:mpeg:dash:23003:3:"
                    "audio_channel_configuration:2011\" value=\"%u\"/>\n"
                    "<SegmentTemplate timescale=\"%u\" initialization=\"init.mp4\" "
                    "media=\"seg-$Number$.m4s\" startNumber=\"%llu\">\n"
                    "<SegmentTimeline>\n",
                    available, published, state->codec, state->samplerate,
                    state->bitrate, state->codec, state->samplerate, channels,
                    timescale,
                    (unsigned long long)(state->seg_head ? state->seg_head->seq
                                                         : state->next_seq)) < 0) {
        free(body);
        return NULL;
    }

    for (seg = state->seg_head; seg; seg = seg->next) {
        if (mp4_appendf(&body, &len, cap, "<S t=\"%llu\" d=\"%llu\" r=\"0\"/>\n",
                        (unsigned long long)seg->tfdt,
                        (unsigned long long)seg->duration_ts) < 0) {
            free(body);
            return NULL;
        }
    }

    if (mp4_appendf(&body, &len, cap,
                    "</SegmentTimeline>\n"
                    "</SegmentTemplate>\n"
                    "</Representation>\n"
                    "</AdaptationSet>\n"
                    "</Period>\n"
                    "</MPD>\n") < 0) {
        free(body);
        return NULL;
    }

    *out_len = len;
    return body;
}

static int mp4_parse_range(const char *range, size_t total,
                           size_t *out_start, size_t *out_len)
{
    const char *p;
    unsigned long long first = 0, last = 0;
    int has_first = 0, has_last = 0;
    size_t start, len;

    if (!range || total == 0)
        return 0;
    if (tolower((unsigned char)range[0]) != 'b' ||
        tolower((unsigned char)range[1]) != 'y' ||
        tolower((unsigned char)range[2]) != 't' ||
        tolower((unsigned char)range[3]) != 'e' ||
        tolower((unsigned char)range[4]) != 's' ||
        range[5] != '=')
        return 0;

    p = range + 6;
    while (*p == ' ' || *p == '\t')
        p++;

    if (*p == '-') {
        p++;
        if (!isdigit((unsigned char)*p))
            return 0;
        while (isdigit((unsigned char)*p)) {
            last = last * 10 + (unsigned long long)(*p - '0');
            if (last > (unsigned long long)total)
                last = (unsigned long long)total;
            has_last = 1;
            p++;
        }
        if (!has_last || last == 0)
            return 0;
        start = (last >= total) ? 0 : (size_t)(total - last);
        len = total - start;
    }
    else {
        if (!isdigit((unsigned char)*p))
            return 0;
        while (isdigit((unsigned char)*p)) {
            first = first * 10 + (unsigned long long)(*p - '0');
            if (first > (unsigned long long)total)
                first = (unsigned long long)total + 1;
            has_first = 1;
            p++;
        }
        if (!has_first || *p != '-')
            return 0;
        p++;
        if (isdigit((unsigned char)*p)) {
            while (isdigit((unsigned char)*p)) {
                last = last * 10 + (unsigned long long)(*p - '0');
                if (last > (unsigned long long)total)
                    last = (unsigned long long)total;
                has_last = 1;
                p++;
            }
        }
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p != 0)
            return 0;
        if (first >= total)
            return 0;
        start = (size_t)first;
        if (has_last) {
            if (last < first)
                return 0;
            len = (size_t)(last - first + 1);
        }
        else {
            len = total - start;
        }
    }

    *out_start = start;
    *out_len = len;
    return 1;
}

static int mp4_send_buffer(client_t *client, const char *contenttype,
                           const unsigned char *body, size_t body_len,
                           int head_only)
{
    refbuf_t *refbuf;
    size_t cap, start = 0, send_len = body_len, body_off = 0;
    ssize_t header_len;
    int extra;
    int partial = 0;
    int status = 200;
    char range_line[96];
    const char *range = httpp_getvar(client->parser, "range");

    range_line[0] = 0;
    if (range && mp4_parse_range(range, body_len, &start, &send_len)) {
        partial = 1;
        status = 206;
        body_off = start;
        snprintf(range_line, sizeof(range_line),
                 "Content-Range: bytes %zu-%zu/%zu\r\n",
                 start, start + send_len - 1, body_len);
    }

    if (head_only) {
        cap = 4096;
    }
    else {
        if (send_len > UINT32_MAX - 4096)
            return -1;
        cap = send_len + 4096;
    }
    refbuf = refbuf_new((unsigned int)cap);
    if (!refbuf)
        return -1;

    header_len = util_http_build_header(refbuf->data, cap, 0, 0, status, NULL,
                                        contenttype, NULL, NULL, NULL, client);
    if (header_len <= 0) {
        refbuf_release(refbuf);
        return -1;
    }

    extra = snprintf(refbuf->data + header_len, cap - (size_t)header_len,
                     "Accept-Ranges: bytes\r\n"
                     "Content-Length: %zu\r\n"
                     "%s"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"
                     "Access-Control-Allow-Headers: Range\r\n"
                     "Access-Control-Expose-Headers: Accept-Ranges, Content-Length, Content-Range\r\n"
                     "\r\n",
                     send_len, range_line);
    if (extra <= 0 || (size_t)header_len + (size_t)extra > cap ||
        (size_t)header_len + (size_t)extra + (head_only ? 0 : send_len) > cap) {
        refbuf_release(refbuf);
        return -1;
    }

    if (!head_only && send_len > 0)
        memcpy(refbuf->data + header_len + extra, body + body_off, send_len);
    refbuf->len = (unsigned int)((size_t)header_len + (size_t)extra +
                                 (head_only ? 0 : send_len));

    refbuf_release(client->refbuf);
    client->refbuf = refbuf;
    client->pos = 0;
    client->respcode = status;
    (void)partial;

    return fserve_add_client(client, NULL);
}

static int mp4_send_error(client_t *client, int status, const char *message,
                          int head_only)
{
    char body[256];
    int n;
    refbuf_t *refbuf;
    ssize_t header_len;
    int extra;

    n = snprintf(body, sizeof(body), "%s\n", message ? message : "error");
    if (n <= 0)
        n = 1;

    refbuf = refbuf_new(4096 + (unsigned int)n);
    if (!refbuf)
        return -1;

    header_len = util_http_build_header(refbuf->data, 4096 + (size_t)n, 0, 0,
                                        status, NULL, "text/plain", "utf-8",
                                        NULL, NULL, client);
    if (header_len <= 0) {
        refbuf_release(refbuf);
        return -1;
    }

    extra = snprintf(refbuf->data + header_len, 4096 + (size_t)n - (size_t)header_len,
                     "Content-Length: %d\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "\r\n", n);
    if (extra <= 0 || (size_t)header_len + (size_t)extra + (head_only ? 0 : (size_t)n) > 4096 + (size_t)n) {
        refbuf_release(refbuf);
        return -1;
    }

    if (!head_only)
        memcpy(refbuf->data + header_len + extra, body, (size_t)n);
    refbuf->len = (unsigned int)((size_t)header_len + (size_t)extra +
                                 (head_only ? 0 : (size_t)n));

    refbuf_release(client->refbuf);
    client->refbuf = refbuf;
    client->pos = 0;
    client->respcode = status;

    return fserve_add_client(client, NULL);
}

int format_mp4_send_classic_denied(client_t *client)
{
    return mp4_send_error(client, 403,
                          "Classic progressive stream is not enabled for this mount", 0);
}

static int mp4_path_leaf(const char *uri, char *mount, size_t mount_len,
                         char *leaf, size_t leaf_len)
{
    const char *end;
    const char *slash;
    size_t n;
    size_t m;

    if (!uri || uri[0] != '/')
        return -1;

    end = strpbrk(uri, "?#");
    if (!end)
        end = uri + strlen(uri);

    slash = end;
    while (slash > uri && slash[-1] != '/')
        slash--;

    if (slash == uri)
        return -1;

    m = (size_t)(slash - uri - 1);
    if (m == 0 || m >= mount_len)
        return -1;
    memcpy(mount, uri, m);
    mount[m] = 0;

    n = (size_t)(end - slash);
    if (n == 0 || n >= leaf_len)
        return -1;
    memcpy(leaf, slash, n);
    leaf[n] = 0;

    return 0;
}

static int mp4_parse_seg_number(const char *leaf, uint64_t *seq)
{
    char *end = NULL;
    unsigned long long value;

    if (strncmp(leaf, "seg-", 4) != 0)
        return -1;
    if (strlen(leaf) < 9 || strcmp(leaf + strlen(leaf) - 4, ".m4s") != 0)
        return -1;

    value = strtoull(leaf + 4, &end, 10);
    if (!end || *end != '.')
        return -1;

    *seq = (uint64_t)value;
    return 0;
}

int format_mp4_handle_request(client_t *client)
{
    char mount[512];
    char leaf[128];
    const char *uri = client->uri;
    source_t *source = NULL;
    format_plugin_t *format = NULL;
    mp4_state_t *state = NULL;
    unsigned char *copy = NULL;
    size_t copy_len = 0;
    char *text = NULL;
    size_t text_len = 0;
    const char *contenttype = NULL;
    uint64_t seq = 0;
    int is_hls = 0;
    int is_master = 0;
    int is_dash = 0;
    int is_init = 0;
    int is_segment = 0;
    int is_head = (client->parser->req_type == httpp_req_head);

    if (mp4_path_leaf(uri, mount, sizeof(mount), leaf, sizeof(leaf)) < 0)
        return 0;

    if (!strcmp(leaf, "hls.m3u8") || !strcmp(leaf, "index.m3u8")) {
        is_hls = 1;
    } else if (!strcmp(leaf, "master.m3u8")) {
        is_master = 1;
    } else if (!strcmp(leaf, "manifest.mpd") || !strcmp(leaf, "dash.mpd")) {
        is_dash = 1;
    } else if (!strcmp(leaf, "init.mp4")) {
        is_init = 1;
    } else if (mp4_parse_seg_number(leaf, &seq) == 0) {
        is_segment = 1;
    } else {
        return 0;
    }

    avl_tree_rlock(global.source_tree);
    source = source_find_mount_raw(mount);
    if (!source || !source->running || !source->format ||
        source->format->type != FORMAT_TYPE_MP4 || !source->shutdown_rwlock) {
        avl_tree_unlock(global.source_tree);
        return 0;
    }

    thread_rwlock_rlock(source->shutdown_rwlock);
    format = source->format;
    if (!format || format->type != FORMAT_TYPE_MP4) {
        thread_rwlock_unlock(source->shutdown_rwlock);
        avl_tree_unlock(global.source_tree);
        return 0;
    }
    state = format->_state;

    thread_mutex_lock(&state->lock);

    if (is_hls) {
        if (!(state->protocols & FORMAT_MP4_PROTOCOL_HLS)) {
            thread_mutex_unlock(&state->lock);
            thread_rwlock_unlock(source->shutdown_rwlock);
            avl_tree_unlock(global.source_tree);
            mp4_send_error(client, 404, "HLS is not enabled for this mount", is_head);
            return 1;
        }
        if (!state->have_init) {
            thread_mutex_unlock(&state->lock);
            thread_rwlock_unlock(source->shutdown_rwlock);
            avl_tree_unlock(global.source_tree);
            mp4_send_error(client, 503, "HLS stream is not ready", is_head);
            return 1;
        }
        text = mp4_build_hls(state, &text_len);
        contenttype = "application/vnd.apple.mpegurl";
    } else if (is_master) {
        if (!(state->protocols & FORMAT_MP4_PROTOCOL_HLS)) {
            thread_mutex_unlock(&state->lock);
            thread_rwlock_unlock(source->shutdown_rwlock);
            avl_tree_unlock(global.source_tree);
            mp4_send_error(client, 404, "HLS is not enabled for this mount", is_head);
            return 1;
        }
        if (!state->have_init) {
            thread_mutex_unlock(&state->lock);
            thread_rwlock_unlock(source->shutdown_rwlock);
            avl_tree_unlock(global.source_tree);
            mp4_send_error(client, 503, "HLS stream is not ready", is_head);
            return 1;
        }
        text = mp4_build_master(state, &text_len);
        contenttype = "application/vnd.apple.mpegurl";
    } else if (is_dash) {
        if (!(state->protocols & FORMAT_MP4_PROTOCOL_DASH)) {
            thread_mutex_unlock(&state->lock);
            thread_rwlock_unlock(source->shutdown_rwlock);
            avl_tree_unlock(global.source_tree);
            mp4_send_error(client, 404, "DASH is not enabled for this mount", is_head);
            return 1;
        }
        if (!state->have_init) {
            thread_mutex_unlock(&state->lock);
            thread_rwlock_unlock(source->shutdown_rwlock);
            avl_tree_unlock(global.source_tree);
            mp4_send_error(client, 503, "DASH stream is not ready", is_head);
            return 1;
        }
        text = mp4_build_dash(state, &text_len);
        contenttype = "application/dash+xml";
    } else if (is_init) {
        if (!(state->protocols & (FORMAT_MP4_PROTOCOL_HLS | FORMAT_MP4_PROTOCOL_DASH))) {
            thread_mutex_unlock(&state->lock);
            thread_rwlock_unlock(source->shutdown_rwlock);
            avl_tree_unlock(global.source_tree);
            mp4_send_error(client, 404, "HLS/DASH are not enabled for this mount", is_head);
            return 1;
        }
        if (!state->have_init) {
            thread_mutex_unlock(&state->lock);
            thread_rwlock_unlock(source->shutdown_rwlock);
            avl_tree_unlock(global.source_tree);
            mp4_send_error(client, 503, "init segment is not ready", is_head);
            return 1;
        }
        copy = malloc(state->init_len);
        if (copy) {
            memcpy(copy, state->init, state->init_len);
            copy_len = state->init_len;
        }
        contenttype = "audio/mp4";
    } else if (is_segment) {
        mp4_segment_t *seg;
        if (!(state->protocols & (FORMAT_MP4_PROTOCOL_HLS | FORMAT_MP4_PROTOCOL_DASH))) {
            thread_mutex_unlock(&state->lock);
            thread_rwlock_unlock(source->shutdown_rwlock);
            avl_tree_unlock(global.source_tree);
            mp4_send_error(client, 404, "HLS/DASH are not enabled for this mount", is_head);
            return 1;
        }
        for (seg = state->seg_head; seg; seg = seg->next) {
            if (seg->seq == seq) {
                copy = malloc(seg->len);
                if (copy) {
                    memcpy(copy, seg->data, seg->len);
                    copy_len = seg->len;
                }
                break;
            }
        }
        contenttype = "audio/iso.segment";
    }

    thread_mutex_unlock(&state->lock);

    if (!is_head && (is_hls || is_master || is_dash || is_init || is_segment) &&
        (text || copy)) {
        unsigned int proto = (is_hls || is_master) ? FORMAT_MP4_PROTOCOL_HLS :
                             is_dash ? FORMAT_MP4_PROTOCOL_DASH : 0;
        mp4_listener_track(state, client, proto,
                           (is_init || is_segment) ? 1 : 0);
    }

    thread_rwlock_unlock(source->shutdown_rwlock);
    avl_tree_unlock(global.source_tree);

    if (is_segment && !copy) {
        mp4_send_error(client, 404, "segment not found", is_head);
        return 1;
    }

    if ((is_hls || is_master || is_dash) && !text) {
        mp4_send_error(client, 500, "could not build manifest", is_head);
        return 1;
    }

    if ((is_init || is_segment) && !copy) {
        mp4_send_error(client, 500, "out of memory", is_head);
        return 1;
    }

    if (text) {
        int ret = mp4_send_buffer(client, contenttype, (unsigned char *)text,
                                  text_len, is_head);
        free(text);
        return ret < 0 ? 1 : 1;
    }

    if (copy) {
        int ret = mp4_send_buffer(client, contenttype, copy, copy_len, is_head);
        free(copy);
        return ret < 0 ? 1 : 1;
    }

    return 0;
}
