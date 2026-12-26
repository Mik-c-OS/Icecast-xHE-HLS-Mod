/* -*- c-basic-offset: 4; -*- */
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
 * Copyright 2011-2022, Philipp "ph3-der-loewe" Schafft <lion@lion.leolix.org>,
 */

/* format_mp3.c
 **
 ** format plugin for mp3
 **
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#ifdef HAVE_STRINGS_H
# include <strings.h>
#endif

#include <igloo/sp.h>
#include <igloo/error.h>

#include "global.h"
#include "refbuf.h"
#include "event.h"
#include "source.h"
#include "client.h"
#include "connection.h"
#include "event_stream.h"
#include "fserve.h"
#include "util.h"
#include "common/thread/thread.h"
#include "common/avl/avl.h"

#include "stats.h"
#include "format.h"
#include "common/httpp/httpp.h"

#include "logging.h"

#include "format_mp3.h"
#include "remux.h"

#define CATMODULE "format-mp3"

/* Note that this seems to be 8192 in shoutcast - perhaps we want to be the
 * same for compability with crappy clients?
 */
#define ICY_METADATA_INTERVAL 16000

static void format_mp3_free_plugin(format_plugin_t *self);
static refbuf_t *mp3_get_filter_meta (source_t *source);
static refbuf_t *mp3_get_no_meta (source_t *source);

static int  format_mp3_create_client_data (source_t *source, client_t *client);
static void free_mp3_client_data (client_t *client);
static int format_mp3_write_buf_to_client(client_t *client);
static void write_mp3_to_file (source_t *source, refbuf_t *refbuf);
static void mp3_set_tag (format_plugin_t *plugin, const char *tag, const char *in_value, const char *charset);
static void format_mp3_apply_settings(client_t *client, format_plugin_t *format, mount_proxy *mount);


typedef struct {
    unsigned int interval;
    int metadata_offset;
    unsigned int since_meta_block;
    int in_metadata;
    refbuf_t *associated;
} mp3_client_data;


/* ---- Experimental segmented MP3 streaming (HLS / DASH) ------------------ */

#define MP3_PROTOCOL_CLASSIC  0x01u
#define MP3_PROTOCOL_HLS      0x02u
#define MP3_PROTOCOL_DASH     0x04u
#define MP3_SEGMENT_WINDOW    12
#define MP3_SEGMENT_TARGET_S  2.0
#define MP3_DEFAULT_BITRATE   128000U

typedef struct mp3_segment_tag {
    struct mp3_segment_tag *next;
    uint64_t seq;
    uint64_t start_ms;
    uint64_t duration_ms;
    unsigned char *data;
    size_t len;
} mp3_segment_t;

typedef struct {
    mutex_t lock;
    unsigned char *acc;
    size_t acc_len;
    size_t acc_cap;
    unsigned char *cur;
    size_t cur_len;
    size_t cur_cap;
    double cur_dur;
    mp3_segment_t *head;
    mp3_segment_t *tail;
    unsigned int count;
    uint64_t next_seq;
    uint64_t next_dts_ms;
    unsigned int samplerate;
    unsigned int channels;
    unsigned int bitrate;
} mp3_seg_state_t;

static int mp3_token_eq(const char *s, size_t len, const char *lit)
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

static unsigned int mp3_parse_protocols(const char *value)
{
    unsigned int bits = 0;
    const char *p = value;

    while (p && *p) {
        const char *start;
        size_t len;

        while (*p == ',' || *p == ' ' || *p == '\t')
            p++;
        start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t')
            p++;
        len = (size_t)(p - start);
        if (!len)
            continue;
        if (mp3_token_eq(start, len, "classic"))
            bits |= MP3_PROTOCOL_CLASSIC;
        else if (mp3_token_eq(start, len, "hls"))
            bits |= MP3_PROTOCOL_HLS;
        else if (mp3_token_eq(start, len, "dash"))
            bits |= MP3_PROTOCOL_DASH;
    }
    return bits;
}

static int mp3_buf_append(unsigned char **buf, size_t *len, size_t *cap,
                          const void *data, size_t n)
{
    size_t need;
    size_t newcap;

    if (n == 0)
        return 0;
    if (n > SIZE_MAX - *len)
        return -1;
    need = *len + n;
    if (need > *cap) {
        newcap = *cap ? *cap : 4096;
        while (newcap < need) {
            if (newcap > SIZE_MAX / 2)
                return -1;
            newcap *= 2;
        }
        {
            unsigned char *tmp = realloc(*buf, newcap);
            if (!tmp)
                return -1;
            *buf = tmp;
            *cap = newcap;
        }
    }
    memcpy(*buf + *len, data, n);
    *len = need;
    return 0;
}

/* Parses one MPEG audio frame header. Returns 1 on a valid header. */
static int mp3_parse_frame(const unsigned char *p, size_t len,
                           unsigned int *frame_len, unsigned int *samples,
                           unsigned int *samplerate, unsigned int *channels,
                           unsigned int *bitrate_bps)
{
    static const unsigned int sr_tab[3][3] = {
        { 44100, 48000, 32000 },
        { 22050, 24000, 16000 },
        { 11025, 12000, 8000 }
    };
    static const unsigned int br1[3][15] = {
        { 0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448 },
        { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384 },
        { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320 }
    };
    static const unsigned int br2[3][15] = {
        { 0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256 },
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 },
        { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 }
    };
    unsigned int version, layer_bits, layer, br_idx, sr_idx, padding;
    unsigned int sr, br, padding_bit, flen, spf, vrow;
    unsigned char b1, b2, b3;

    if (len < 4)
        return 0;
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0)
        return 0;
    b1 = p[1];
    b2 = p[2];
    b3 = p[3];
    version = (b1 >> 3) & 0x03;
    if (version == 1)
        return 0;
    layer_bits = (b1 >> 1) & 0x03;
    if (layer_bits == 0)
        return 0;
    layer = 4 - layer_bits; /* 1 = Layer I, 2 = Layer II, 3 = Layer III */
    br_idx = (b2 >> 4) & 0x0F;
    if (br_idx == 0 || br_idx == 15)
        return 0;
    sr_idx = (b2 >> 2) & 0x03;
    if (sr_idx == 3)
        return 0;
    padding_bit = (b2 >> 1) & 0x01;
    if (version == 3) {
        vrow = 0;
        br = br1[layer - 1][br_idx];
    } else {
        vrow = (version == 2) ? 1 : 2;
        br = br2[layer - 1][br_idx];
    }
    if (br == 0)
        return 0;
    sr = sr_tab[vrow][sr_idx];
    padding = padding_bit;
    if (layer == 1) {
        flen = ((12U * br * 1000U) / sr + padding) * 4U;
        spf = 384;
    } else if (layer == 2) {
        flen = (144U * br * 1000U) / sr + padding;
        spf = 1152;
    } else {
        if (version == 3) {
            flen = (144U * br * 1000U) / sr + padding;
            spf = 1152;
        } else {
            flen = (72U * br * 1000U) / sr + padding;
            spf = 576;
        }
    }
    if (flen < 4 || flen > 8192)
        return 0;
    *frame_len = flen;
    *samples = spf;
    *samplerate = sr;
    *channels = (((b3 >> 6) & 0x03) == 3) ? 1 : 2;
    *bitrate_bps = br * 1000U;
    return 1;
}

static void mp3_seg_clear_locked(mp3_seg_state_t *s)
{
    while (s->head) {
        mp3_segment_t *seg = s->head;
        s->head = seg->next;
        free(seg->data);
        free(seg);
    }
    s->tail = NULL;
    s->count = 0;
}

static mp3_seg_state_t *mp3_seg_create(source_t *source)
{
    mp3_seg_state_t *s = calloc(1, sizeof(*s));
    const char *bitrate;

    if (!s)
        return NULL;
    thread_mutex_create(&s->lock);
    s->next_seq = 1;
    s->samplerate = 44100;
    s->channels = 2;
    s->bitrate = MP3_DEFAULT_BITRATE;
    bitrate = httpp_getvar(source->parser, "ice-bitrate");
    if (bitrate) {
        long value = strtol(bitrate, NULL, 10);
        if (value > 0)
            s->bitrate = (unsigned int)value * 1000U;
    }
    return s;
}

static void mp3_seg_destroy(mp3_seg_state_t *s)
{
    if (!s)
        return;
    mp3_seg_clear_locked(s);
    free(s->acc);
    free(s->cur);
    thread_mutex_destroy(&s->lock);
    free(s);
}

static void mp3_seg_push_locked(mp3_seg_state_t *s, const unsigned char *data,
                                size_t len, unsigned int channels,
                                unsigned int samplerate, unsigned int bitrate)
{
    mp3_segment_t *seg;
    unsigned int dur_ms;

    if (len == 0)
        return;
    dur_ms = (unsigned int)(s->cur_dur * 1000.0 + 0.5);
    if (dur_ms < 1)
        dur_ms = 1;
    seg = calloc(1, sizeof(*seg));
    if (!seg)
        return;
    seg->data = malloc(len);
    if (!seg->data) {
        free(seg);
        return;
    }
    memcpy(seg->data, data, len);
    seg->len = len;
    seg->seq = s->next_seq++;
    seg->start_ms = s->next_dts_ms;
    seg->duration_ms = dur_ms;
    s->next_dts_ms += dur_ms;
    if (s->tail)
        s->tail->next = seg;
    else
        s->head = seg;
    s->tail = seg;
    s->count++;
    if (samplerate)
        s->samplerate = samplerate;
    if (channels)
        s->channels = channels;
    if (bitrate)
        s->bitrate = bitrate;
    while (s->count > MP3_SEGMENT_WINDOW) {
        mp3_segment_t *old = s->head;
        s->head = old->next;
        free(old->data);
        free(old);
        s->count--;
    }
}

static void mp3_seg_feed(mp3_state *ms, const unsigned char *data, size_t len)
{
    mp3_seg_state_t *s;
    size_t off = 0;

    if (!ms || !ms->seg || !data || !len)
        return;
    s = (mp3_seg_state_t *)ms->seg;

    thread_mutex_lock(&s->lock);
    if (mp3_buf_append(&s->acc, &s->acc_len, &s->acc_cap, data, len) < 0) {
        thread_mutex_unlock(&s->lock);
        return;
    }
    while (s->acc_len - off >= 4) {
        unsigned int flen = 0, spf = 0, sr = 0, ch = 0, br = 0;

        if (!mp3_parse_frame(s->acc + off, s->acc_len - off,
                             &flen, &spf, &sr, &ch, &br)) {
            off++;
            continue;
        }
        if (s->acc_len - off < flen)
            break;
        if (mp3_buf_append(&s->cur, &s->cur_len, &s->cur_cap,
                           s->acc + off, flen) < 0) {
            off = s->acc_len;
            break;
        }
        s->cur_dur += (double)spf / (double)sr;
        s->samplerate = sr;
        s->channels = ch;
        s->bitrate = br;
        off += flen;
        if (s->cur_dur >= MP3_SEGMENT_TARGET_S) {
            mp3_seg_push_locked(s, s->cur, s->cur_len, ch, sr, br);
            s->cur_len = 0;
            s->cur_dur = 0.0;
        }
    }
    if (off > 0) {
        memmove(s->acc, s->acc + off, s->acc_len - off);
        s->acc_len -= off;
    }
    thread_mutex_unlock(&s->lock);
}

/* Feeds the classic MP3 frames into the generic fMP4 remuxer when HLS/DASH
   use the fMP4 container (X-BUTT-MP3-HLS-Container: fmp4). */
static void mp3_fmp4_tap(source_t *source, const unsigned char *data, size_t len)
{
    mp3_state *ms = (mp3_state *)source->format->_state;
    format_plugin_t *plugin = source->format;
    struct remux_stream *rs;
    size_t off = 0;

    if (ms == NULL || plugin == NULL || data == NULL || len == 0)
        return;
    if (ms->fmp4_len + len > ms->fmp4_cap) {
        size_t ncap = ms->fmp4_cap ? ms->fmp4_cap : 4096;
        unsigned char *nd;
        while (ncap < ms->fmp4_len + len) {
            if (ncap > SIZE_MAX / 2)
                return;
            ncap *= 2;
        }
        nd = realloc(ms->fmp4_acc, ncap);
        if (nd == NULL)
            return;
        ms->fmp4_acc = nd;
        ms->fmp4_cap = ncap;
    }
    memcpy(ms->fmp4_acc + ms->fmp4_len, data, len);
    ms->fmp4_len += len;

    while (ms->fmp4_len - off >= 4) {
        unsigned int flen = 0, spf = 0, sr = 0, ch = 0, br = 0;

        if (!mp3_parse_frame(ms->fmp4_acc + off, ms->fmp4_len - off,
                             &flen, &spf, &sr, &ch, &br)) {
            off++;
            continue;
        }
        if (ms->fmp4_len - off < flen)
            break;
        rs = (struct remux_stream *)plugin->remux;
        if (rs == NULL)
            rs = remux_open_mp3(plugin, source, sr, ch, spf);
        if (rs != NULL)
            remux_feed_mp3(rs, ms->fmp4_acc + off, (int)flen, spf);
        off += flen;
    }
    if (off > 0) {
        memmove(ms->fmp4_acc, ms->fmp4_acc + off, ms->fmp4_len - off);
        ms->fmp4_len -= off;
    }
    if (ms->fmp4_len > 16384) {
        /* Defensive: never let non-frame garbage grow without bound. */
        ms->fmp4_len = 0;
    }
}

static void mp3_stream_tap(source_t *source, const unsigned char *data, size_t len)
{
    mp3_state *ms = (mp3_state *)source->format->_state;

    if (ms == NULL || data == NULL || len == 0)
        return;
    if (ms->hls_fmp4)
        mp3_fmp4_tap(source, data, len);
    else
        mp3_seg_feed(ms, data, len);
}

static int mp3_appendf(char **buf, size_t *len, size_t cap, const char *fmt, ...)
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

static void mp3_iso8601(time_t value, char *buf, size_t len)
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

static char *mp3_build_hls(mp3_seg_state_t *s, size_t *out_len)
{
    const size_t cap = 4096 + MP3_SEGMENT_WINDOW * 128;
    char *body = malloc(cap);
    size_t len = 0;
    mp3_segment_t *seg;
    unsigned int target = 2;
    uint64_t max_dur = 0;

    if (!body)
        return NULL;
    for (seg = s->head; seg; seg = seg->next) {
        if (seg->duration_ms > max_dur)
            max_dur = seg->duration_ms;
    }
    if (max_dur > 0)
        target = (unsigned int)((max_dur + 999) / 1000);
    if (target < 1)
        target = 1;

    if (mp3_appendf(&body, &len, cap, "#EXTM3U\n") < 0 ||
        mp3_appendf(&body, &len, cap, "#EXT-X-VERSION:3\n") < 0 ||
        mp3_appendf(&body, &len, cap, "#EXT-X-TARGETDURATION:%u\n", target) < 0 ||
        mp3_appendf(&body, &len, cap, "#EXT-X-MEDIA-SEQUENCE:%llu\n",
                    (unsigned long long)(s->head ? s->head->seq : s->next_seq)) < 0 ||
        mp3_appendf(&body, &len, cap, "#EXT-X-INDEPENDENT-SEGMENTS\n") < 0) {
        free(body);
        return NULL;
    }
    for (seg = s->head; seg; seg = seg->next) {
        if (mp3_appendf(&body, &len, cap, "#EXTINF:%.3f,\n",
                        (double)seg->duration_ms / 1000.0) < 0 ||
            mp3_appendf(&body, &len, cap, "chunk-%llu.mp3\n",
                        (unsigned long long)seg->seq) < 0) {
            free(body);
            return NULL;
        }
    }
    *out_len = len;
    return body;
}

static char *mp3_build_dash(mp3_seg_state_t *s, size_t *out_len)
{
    const size_t cap = 4096 + MP3_SEGMENT_WINDOW * 160;
    char *body = malloc(cap);
    size_t len = 0;
    char available[64];
    char published[64];
    mp3_segment_t *seg;
    unsigned int samplerate = s->samplerate ? s->samplerate : 44100;
    unsigned int channels = s->channels ? s->channels : 2;
    unsigned int bandwidth = s->bitrate ? s->bitrate : MP3_DEFAULT_BITRATE;

    if (!body)
        return NULL;
    mp3_iso8601(time(NULL), available, sizeof(available));
    mp3_iso8601(time(NULL), published, sizeof(published));

    if (mp3_appendf(&body, &len, cap,
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" "
                    "profiles=\"urn:mpeg:dash:profile:isoff-live:2011\" "
                    "type=\"dynamic\" minimumUpdatePeriod=\"PT2S\" "
                    "availabilityStartTime=\"%s\" publishTime=\"%s\" "
                    "timeShiftBufferDepth=\"PT30S\" suggestedPresentationDelay=\"PT6S\" "
                    "minBufferTime=\"PT2S\">\n"
                    "<Period id=\"p0\" start=\"PT0S\">\n"
                    "<AdaptationSet id=\"0\" contentType=\"audio\" mimeType=\"audio/mpeg\" "
                    "startWithSAP=\"1\" segmentAlignment=\"true\" subsegmentAlignment=\"true\" "
                    "subsegmentStartsWithSAP=\"1\" bitstreamSwitching=\"true\">\n"
                    "<Representation id=\"audio\" mimeType=\"audio/mpeg\" codecs=\"mp3\" "
                    "bandwidth=\"%u\" audioSamplingRate=\"%u\">\n"
                    "<AudioChannelConfiguration schemeIdUri=\"urn:mpeg:dash:23003:3:"
                    "audio_channel_configuration:2011\" value=\"%u\"/>\n"
                    "<SegmentTemplate timescale=\"1000\" media=\"chunk-$Number$.mp3\" "
                    "startNumber=\"%llu\">\n"
                    "<SegmentTimeline>\n",
                    available, published, bandwidth, samplerate, channels,
                    (unsigned long long)(s->head ? s->head->seq : s->next_seq)) < 0) {
        free(body);
        return NULL;
    }
    for (seg = s->head; seg; seg = seg->next) {
        if (mp3_appendf(&body, &len, cap, "<S t=\"%llu\" d=\"%llu\" r=\"0\"/>\n",
                        (unsigned long long)seg->start_ms,
                        (unsigned long long)seg->duration_ms) < 0) {
            free(body);
            return NULL;
        }
    }
    if (mp3_appendf(&body, &len, cap,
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

static int mp3_send_buffer(client_t *client, const char *contenttype,
                           const unsigned char *body, size_t body_len)
{
    refbuf_t *refbuf;
    size_t cap;
    ssize_t header_len;
    int extra;

    if (body_len > UINT32_MAX - 4096)
        return -1;
    cap = body_len + 4096;
    refbuf = refbuf_new((unsigned int)cap);
    if (!refbuf)
        return -1;
    header_len = util_http_build_header(refbuf->data, cap, 0, 0, 200, NULL,
                                        contenttype, NULL, NULL, NULL, client);
    if (header_len <= 0) {
        refbuf_release(refbuf);
        return -1;
    }
    extra = snprintf(refbuf->data + header_len, cap - (size_t)header_len,
                     "Content-Length: %zu\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Access-Control-Allow-Methods: GET, OPTIONS\r\n"
                     "Access-Control-Allow-Headers: Range\r\n"
                     "Access-Control-Expose-Headers: Content-Length, Content-Range\r\n"
                     "\r\n",
                     body_len);
    if (extra <= 0 || (size_t)header_len + (size_t)extra + body_len > cap) {
        refbuf_release(refbuf);
        return -1;
    }
    memcpy(refbuf->data + header_len + extra, body, body_len);
    refbuf->len = (unsigned int)((size_t)header_len + (size_t)extra + body_len);

    refbuf_release(client->refbuf);
    client->refbuf = refbuf;
    client->pos = 0;
    client->respcode = 200;
    return fserve_add_client(client, NULL);
}

static int mp3_send_error(client_t *client, int status, const char *message)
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
    if (extra <= 0 || (size_t)header_len + (size_t)extra + (size_t)n > 4096 + (size_t)n) {
        refbuf_release(refbuf);
        return -1;
    }
    memcpy(refbuf->data + header_len + extra, body, (size_t)n);
    refbuf->len = (unsigned int)((size_t)header_len + (size_t)extra + (size_t)n);
    refbuf_release(client->refbuf);
    client->refbuf = refbuf;
    client->pos = 0;
    client->respcode = status;
    return fserve_add_client(client, NULL);
}

static int mp3_path_leaf(const char *uri, char *mount, size_t mount_len,
                         char *leaf, size_t leaf_len)
{
    const char *end;
    const char *slash;
    size_t n, m;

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

static int mp3_parse_chunk_number(const char *leaf, uint64_t *seq)
{
    char *end = NULL;
    unsigned long long value;

    if (strncmp(leaf, "chunk-", 6) != 0)
        return -1;
    if (strlen(leaf) < 11 || strcmp(leaf + strlen(leaf) - 4, ".mp3") != 0)
        return -1;
    value = strtoull(leaf + 6, &end, 10);
    if (!end || *end != '.')
        return -1;
    *seq = (uint64_t)value;
    return 0;
}

static int mp3_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int mp3_header_hex(source_t *source, const char *name,
                          unsigned char *out, int out_max)
{
    const char *v = httpp_getvar(source->parser, name);
    int n = 0;

    if (!v)
        return 0;
    while (*v && n < out_max) {
        int hi, lo;
        while (*v == ' ' || *v == '\t' || *v == ':' || *v == '-' || *v == ',')
            v++;
        if (!*v)
            break;
        hi = mp3_hex_nibble(v[0]);
        lo = v[1] ? mp3_hex_nibble(v[1]) : -1;
        if (hi < 0 || lo < 0)
            break;
        out[n++] = (unsigned char)((hi << 4) | lo);
        v += 2;
    }
    return n;
}

static void mp3_remux_tap(source_t *source, const unsigned char *data, size_t len)
{
    mp3_state *st = (mp3_state *)source->format->_state;
    format_plugin_t *plugin = source->format;
    struct remux_stream *rs = (struct remux_stream *)plugin->remux;

    if (!st->is_aac || data == NULL || len == 0)
        return;
    if (rs == NULL && (st->protocols & (MP3_PROTOCOL_HLS | MP3_PROTOCOL_DASH))) {
        rs = remux_open_aac_from_adts(plugin, source, data, (int)len);
    }
    if (rs != NULL)
        remux_feed_adts(rs, data, (int)len);
}

int format_mp3_classic_enabled(source_t *source)
{
    mp3_state *state;

    if (!source || !source->format || source->format->type != FORMAT_TYPE_GENERIC ||
        !source->format->_state)
        return 1;
    state = (mp3_state *)source->format->_state;
    if (!state->protocols_seen)
        return 1;
    return (state->protocols & MP3_PROTOCOL_CLASSIC) != 0;
}

int format_mp3_handle_request(client_t *client)
{
    char mount[512];
    char leaf[128];
    const char *uri = client->uri;
    source_t *source = NULL;
    format_plugin_t *format = NULL;
    mp3_state *ms = NULL;
    mp3_seg_state_t *s = NULL;
    unsigned char *copy = NULL;
    size_t copy_len = 0;
    char *text = NULL;
    size_t text_len = 0;
    const char *contenttype = NULL;
    const char *errmsg = NULL;
    int errstatus = 0;
    uint64_t seq = 0;
    int is_hls = 0, is_dash = 0, is_segment = 0;

    if (mp3_path_leaf(uri, mount, sizeof(mount), leaf, sizeof(leaf)) < 0)
        return 0;

    if (!strcmp(leaf, "hls.m3u8") || !strcmp(leaf, "index.m3u8"))
        is_hls = 1;
    else if (!strcmp(leaf, "manifest.mpd") || !strcmp(leaf, "dash.mpd"))
        is_dash = 1;
    else if (mp3_parse_chunk_number(leaf, &seq) == 0)
        is_segment = 1;
    else
        return 0;

    avl_tree_rlock(global.source_tree);
    source = source_find_mount_raw(mount);
    if (!source || !source->running || !source->format ||
        source->format->type != FORMAT_TYPE_GENERIC || !source->shutdown_rwlock) {
        avl_tree_unlock(global.source_tree);
        return 0;
    }

    thread_rwlock_rlock(source->shutdown_rwlock);
    format = source->format;
    if (!format || format->type != FORMAT_TYPE_GENERIC || !format->_state) {
        thread_rwlock_unlock(source->shutdown_rwlock);
        avl_tree_unlock(global.source_tree);
        return 0;
    }
    ms = (mp3_state *)format->_state;
    if (ms->hls_fmp4) {
        /* HLS/DASH/init/segments are served as fMP4 by format_remux_handle_request(). */
        thread_rwlock_unlock(source->shutdown_rwlock);
        avl_tree_unlock(global.source_tree);
        return 0;
    }
    if (!ms->seg) {
        thread_rwlock_unlock(source->shutdown_rwlock);
        avl_tree_unlock(global.source_tree);
        return 0;
    }
    s = (mp3_seg_state_t *)ms->seg;

    thread_mutex_lock(&s->lock);
    if (is_hls) {
        if (!(ms->protocols & MP3_PROTOCOL_HLS)) {
            errstatus = 404;
            errmsg = "HLS is not enabled for this mount";
        } else if (!s->head) {
            errstatus = 503;
            errmsg = "HLS stream is not ready";
        } else {
            text = mp3_build_hls(s, &text_len);
            contenttype = "application/vnd.apple.mpegurl";
        }
    } else if (is_dash) {
        if (!(ms->protocols & MP3_PROTOCOL_DASH)) {
            errstatus = 404;
            errmsg = "DASH is not enabled for this mount";
        } else if (!s->head) {
            errstatus = 503;
            errmsg = "DASH stream is not ready";
        } else {
            text = mp3_build_dash(s, &text_len);
            contenttype = "application/dash+xml";
        }
    } else if (is_segment) {
        mp3_segment_t *seg;
        if (!(ms->protocols & (MP3_PROTOCOL_HLS | MP3_PROTOCOL_DASH))) {
            errstatus = 404;
            errmsg = "HLS/DASH are not enabled for this mount";
        } else {
            for (seg = s->head; seg; seg = seg->next) {
                if (seg->seq == seq) {
                    copy = malloc(seg->len);
                    if (copy) {
                        memcpy(copy, seg->data, seg->len);
                        copy_len = seg->len;
                    }
                    break;
                }
            }
            contenttype = "audio/mpeg";
        }
    }
    thread_mutex_unlock(&s->lock);

    thread_rwlock_unlock(source->shutdown_rwlock);
    avl_tree_unlock(global.source_tree);

    if (errstatus) {
        mp3_send_error(client, errstatus, errmsg);
        return 1;
    }
    if (is_segment && !copy) {
        mp3_send_error(client, 404, "segment not found");
        return 1;
    }
    if ((is_hls || is_dash) && !text) {
        mp3_send_error(client, 500, "could not build manifest");
        return 1;
    }
    if (text) {
        mp3_send_buffer(client, contenttype, (unsigned char *)text, text_len);
        free(text);
        return 1;
    }
    if (copy) {
        mp3_send_buffer(client, contenttype, copy, copy_len);
        free(copy);
        return 1;
    }
    return 0;
}

int format_mp3_get_plugin(source_t *source)
{
    const char *metadata;
    format_plugin_t *plugin;
    mp3_state *state = calloc(1, sizeof(mp3_state));
    refbuf_t *meta;
    const char *contenttype;

    plugin = (format_plugin_t *) calloc(1, sizeof(format_plugin_t));
    if (!plugin) {
        free(state);
        return -1;
    }

    state->protocols = MP3_PROTOCOL_CLASSIC;
    {
        const char *ct0 = httpp_getvar(source->parser, "content-type");
        const char *aac_cfg;

        if ((ct0 && (!strncasecmp(ct0, "audio/aac", 9) || !strncasecmp(ct0, "audio/x-aac", 11))) ||
            httpp_getvar(source->parser, "x-butt-aac-config") != NULL)
            state->is_aac = 1;
        (void)aac_cfg;
    }
    {
        const char *target = httpp_getvar(source->parser, "x-butt-mp3-hls-container");
        if (!state->is_aac && target && !strncasecmp(target, "fmp4", 4)) {
            state->hls_fmp4 = 1;
        }
    }
    {
        const char *protocols = httpp_getvar(source->parser, "ice-protocols");
        if (protocols) {
            unsigned int bits = mp3_parse_protocols(protocols);
            state->protocols_seen = 1;
            if (bits)
                state->protocols = bits;
            if (!state->is_aac && !state->hls_fmp4 &&
                (state->protocols & (MP3_PROTOCOL_HLS | MP3_PROTOCOL_DASH))) {
                state->seg = mp3_seg_create(source);
                if (!state->seg) {
                    free(plugin);
                    free(state);
                    return -1;
                }
            }
        }
    }

    {
        char proto_names[48];
        size_t pn = 0;
        proto_names[0] = 0;
        if (state->protocols & MP3_PROTOCOL_CLASSIC) {
            pn += (size_t)snprintf(proto_names + pn, sizeof(proto_names) - pn, "%sclassic", pn ? "," : "");
        }
        if (state->protocols & MP3_PROTOCOL_HLS) {
            pn += (size_t)snprintf(proto_names + pn, sizeof(proto_names) - pn, "%shls", pn ? "," : "");
        }
        if (state->protocols & MP3_PROTOCOL_DASH) {
            pn += (size_t)snprintf(proto_names + pn, sizeof(proto_names) - pn, "%sdash", pn ? "," : "");
        }
        if (pn == 0) {
            snprintf(proto_names, sizeof(proto_names), "classic");
        }
        stats_event(source->mount, "mp4_protocols", proto_names);
        /* In fMP4 HLS/DASH mode the remuxer publishes mp4_ready=1 once its
           init segment is available. */
        stats_event(source->mount, "mp4_ready", state->hls_fmp4 ? "0" : "1");
        stats_event(source->mount, "hls_listeners", "0");
        stats_event(source->mount, "dash_listeners", "0");
    }

    plugin->type = FORMAT_TYPE_GENERIC;
    plugin->get_buffer = mp3_get_no_meta;
    plugin->write_buf_to_client = format_mp3_write_buf_to_client;
    plugin->write_buf_to_file = write_mp3_to_file;
    plugin->create_client_data = format_mp3_create_client_data;
    plugin->free_plugin = format_mp3_free_plugin;
    plugin->set_tag = mp3_set_tag;
    plugin->apply_settings = format_mp3_apply_settings;

    contenttype = httpp_getvar(source->parser, "content-type");
    if (contenttype == NULL) {
        /* We default to MP3 audio for old clients without content types */
        contenttype = "audio/mpeg";
    }

    if (igloo_sp_replace(contenttype, &(plugin->contenttype), igloo_instance) != igloo_ERROR_NONE) {
        ICECAST_LOG_ERROR("Cannot set content type for legacy source %#H. BAD.", source->mount);
    }

    plugin->_state = state;

    /* initial metadata needs to be blank for sending to clients and for
       comparing with new metadata */
    meta = refbuf_new (17);
    memcpy (meta->data, "\001StreamTitle='';", 17);
    state->metadata = meta;
    state->interval = -1;

    metadata = httpp_getvar (source->parser, "icy-metaint");
    if (metadata)
    {
        state->inline_metadata_interval = atoi (metadata);
        if (state->inline_metadata_interval > 0)
        {
            state->offset = 0;
            plugin->get_buffer = mp3_get_filter_meta;
            state->interval = state->inline_metadata_interval;
        }
    }

    vorbis_comment_init(&plugin->vc);
    source->format = plugin;
    thread_mutex_create(&state->url_lock);

    if (state->is_aac && (state->protocols & (MP3_PROTOCOL_HLS | MP3_PROTOCOL_DASH))) {
        unsigned char asc[64];
        int asc_len = mp3_header_hex(source, "x-butt-aac-config", asc, (int)sizeof(asc));
        if (asc_len >= 2)
            remux_open_aac(plugin, source, asc, asc_len, 0);
    }

    /* we are in global locked state here, locked by connection_complete_source(). */
    global.sources_legacy++;

    return 0;
}


static void mp3_set_tag (format_plugin_t *plugin, const char *tag, const char *in_value, const char *charset)
{
    mp3_state *source_mp3 = plugin->_state;
    char *value = NULL;

    /* protect against multiple updaters */
    thread_mutex_lock (&source_mp3->url_lock);

    if (tag==NULL)
    {
        source_mp3->update_metadata = 1;
        thread_mutex_unlock (&source_mp3->url_lock);
        return;
    }

    if (in_value) {
        if (!charset)
            charset = plugin->charset;

        value = util_conv_string (in_value, charset, "UTF-8");
        if (value == NULL)
            value = strdup(in_value);
    } else {
        thread_mutex_unlock(&source_mp3->url_lock);
        return;
    }

    if (strcmp(tag, "title") == 0 || strcmp(tag, "song") == 0) {
        tag = MP3_METADATA_TITLE;
    } else if (strcmp(tag, "artist") == 0) {
        tag = MP3_METADATA_ARTIST;
    } else if (strcmp(tag, "url") == 0) {
        tag = MP3_METADATA_URL;
    }

    format_set_vorbiscomment(plugin, tag, value);
    free (value);

    thread_mutex_unlock (&source_mp3->url_lock);
}


static void filter_shoutcast_metadata (source_t *source, char *metadata, unsigned int meta_len, bool update_vc)
{
    if (metadata)
    {
        char *end, *p;
        int len;

        do
        {
            metadata++;
            if (strncmp (metadata, "StreamTitle='", 13))
                break;
            if ((end = strstr (metadata+13, "\';")) == NULL)
                break;
            len = (end - metadata) - 13;
            p = calloc (1, len+1);
            if (p)
            {
                memcpy (p, metadata+13, len);
                logging_playlist (source->mount, p, source->listeners);
                event_emit_va("format-metadata-changed", EVENT_EXTRA_SOURCE, source, EVENT_EXTRA_LIST_END);
                stats_event_conv (source->mount, "title", p, source->format->charset);
                stats_event_conv (source->mount, "display-title", p, source->format->charset);
                if (update_vc)
                    format_set_vorbiscomment(source->format, MP3_METADATA_TITLE, p);
                yp_touch (source->mount);
                free (p);
                playlist_push_track(source->history, &source->format->vc);
                event_stream_emit_vc(source, &source->format->vc);
            }
        } while (0);
    }
}


static void format_mp3_apply_settings (client_t *client, format_plugin_t *format, mount_proxy *mount)
{
    mp3_state *source_mp3 = format->_state;

    source_mp3->interval = -1;
    free (format->charset);
    format->charset = NULL;

    if (mount)
    {
        if (mount->mp3_meta_interval >= 0)
            source_mp3->interval = mount->mp3_meta_interval;
        if (mount->charset)
            format->charset = strdup (mount->charset);
    }
    if (source_mp3->interval < 0)
    {
        const char *metadata = httpp_getvar (client->parser, "icy-metaint");
        source_mp3->interval = ICY_METADATA_INTERVAL;
        if (metadata)
        {
            int interval = atoi (metadata);
            if (interval > 0)
                source_mp3->interval = interval;
        }
    }

    if (format->charset == NULL) {
        ICECAST_LOG_INFO("No charset given for mount %#H with source client %zu, assuming ISO8859-1", mount ? mount->mountname : NULL, client->con->id);
        format->charset = strdup("ISO8859-1");
    }

    ICECAST_LOG_DEBUG("sending metadata interval %d", source_mp3->interval);
    ICECAST_LOG_DEBUG("charset %s", format->charset);
}


/* called from the source thread when the metadata has been updated.
 * The artist title are checked and made ready for clients to send
 */
static void mp3_set_title(source_t *source)
{
    const char streamtitle[] = "StreamTitle='";
    const char streamurl[] = "StreamUrl='";
    const char *in_url_artist = vorbis_comment_query(&source->format->vc, MP3_METADATA_ARTIST, 0);
    const char *in_url_title = vorbis_comment_query(&source->format->vc, MP3_METADATA_TITLE, 0);
    const char *in_url = vorbis_comment_query(&source->format->vc, MP3_METADATA_URL, 0);
    char *url_artist = NULL;
    char *url_title = NULL;
    char *url = NULL;
    size_t size;
    unsigned char len_byte;
    refbuf_t *p;
    unsigned int len = sizeof(streamtitle) + 2; /* the StreamTitle, quotes, ; and null */
    mp3_state *source_mp3 = source->format->_state;
    const char *charset = source->format->charset;

    /* make sure the url data does not disappear from under us */
    thread_mutex_lock (&source_mp3->url_lock);

    /* work out message length */
    if (in_url_artist) {
        url_artist = util_conv_string(in_url_artist, "UTF-8", charset);
        if (url_artist)
            len += strlen(url_artist);
    }

    if (in_url_title) {
        url_title = util_conv_string(in_url_title, "UTF-8", charset);
        if (url_title)
            len += strlen(url_title);
    }

    if (url_artist && url_title)
        len += 3;

    if (source_mp3->inline_url) {
        char *end = strstr (source_mp3->inline_url, "';");
        if (end)
            len += end - source_mp3->inline_url+2;
    } else if (in_url) {
        url = util_conv_string(in_url, "UTF-8", charset);
        if (url)
            len += strlen(url) + strlen(streamurl) + 2;
    }

#define MAX_META_LEN 255*16
    if (len > MAX_META_LEN)
    {
        thread_mutex_unlock (&source_mp3->url_lock);
        ICECAST_LOG_WARN("Metadata too long at %d chars", len);
        free(url_artist);
        free(url_title);
        free(url);
        return;
    }
    /* work out the metadata len byte */
    len_byte = (len-1) / 16 + 1;

    /* now we know how much space to allocate, +1 for the len byte */
    size = len_byte * 16 + 1;

    p = refbuf_new (size);
    if (p)
    {
        mp3_state *source_mp3 = source->format->_state;
        int r;

        memset (p->data, '\0', size);
        if (url_artist && url_title) {
            r = snprintf (p->data, size, "%c%s%s - %s';", len_byte, streamtitle,
                    url_artist, url_title);
        } else if (url_title) {
            r = snprintf (p->data, size, "%c%s%s';", len_byte, streamtitle,
                    url_title);
        } else {
            r = snprintf (p->data, size, "%c%s';", len_byte, streamtitle);
        }

        if (r > 0)
        {
            if (source_mp3->inline_url)
            {
                char *end = strstr (source_mp3->inline_url, "';");
                ssize_t urllen = size;
                if (end) urllen = end - source_mp3->inline_url + 2;
                if ((ssize_t)(size-r) > urllen)
                    snprintf (p->data+r, size-r, "StreamUrl='%s';", source_mp3->inline_url+11);
            }
            else if (url)
                snprintf (p->data+r, size-r, "StreamUrl='%s';", url);
        }
        ICECAST_LOG_DEBUG("shoutcast metadata block setup with %s", p->data+1);
        filter_shoutcast_metadata (source, p->data, size, false);

        refbuf_release (source_mp3->metadata);
        source_mp3->metadata = p;
    }
    thread_mutex_unlock (&source_mp3->url_lock);

    free(url_artist);
    free(url_title);
    free(url);
}


/* send the appropriate metadata, and return the number of bytes written
 * which is 0 or greater.  Check the client in_metadata value afterwards
 * to see if all metadata has been sent
 */
static int send_stream_metadata (client_t *client, refbuf_t *associated)
{
    int ret = 0;
    char *metadata;
    int meta_len;
    mp3_client_data *client_mp3 = client->format_data;

    /* If there is a change in metadata then send it else
     * send a single zero value byte in its place
     */
    if (associated && associated != client_mp3->associated)
    {
        metadata = associated->data + client_mp3->metadata_offset;
        meta_len = associated->len - client_mp3->metadata_offset;
    }
    else
    {
        if (associated)
        {
            metadata = "\0";
            meta_len = 1;
        }
        else
        {
            char *meta = "\001StreamTitle='';";
            metadata = meta + client_mp3->metadata_offset;
            meta_len = 17 - client_mp3->metadata_offset;
        }
    }
    ret = client_send_bytes(client, metadata, meta_len);

    if (ret == meta_len)
    {
        client_mp3->associated = associated;
        client_mp3->metadata_offset = 0;
        client_mp3->in_metadata = 0;
        client_mp3->since_meta_block = 0;
        return ret;
    }
    if (ret > 0)
        client_mp3->metadata_offset += ret;
    else
        ret = 0;
    client_mp3->in_metadata = 1;

    return ret;
}


/* Handler for writing mp3 data to a client, taking into account whether
 * client has requested shoutcast style metadata updates
 */
static int format_mp3_write_buf_to_client(client_t *client)
{
    int ret, written = 0;
    mp3_client_data *client_mp3 = client->format_data;
    refbuf_t *refbuf = client->refbuf;
    char *buf = refbuf->data + client->pos;
    unsigned int len = refbuf->len - client->pos;

    do
    {
        /* send any unwritten metadata to the client */
        if (client_mp3->in_metadata)
        {
            refbuf_t *associated = refbuf->associated;
            ret = send_stream_metadata(client, associated);

            if (client_mp3->in_metadata)
                break;
            written += ret;
        }
        /* see if we need to send the current metadata to the client */
        if (client_mp3->interval)
        {
            unsigned int remaining = client_mp3->interval -
                client_mp3->since_meta_block;

            /* leading up to sending the metadata block */
            if (remaining <= len)
            {
                /* send any mp3 before the metadata block */
                if (remaining)
                {
                    ret = client_send_bytes (client, buf, remaining);

                    if (ret > 0)
                    {
                        client_mp3->since_meta_block += ret;
                        client->pos += ret;
                    }
                    if (ret < (int)remaining)
                        break;
                    written += ret;
                }
                ret = send_stream_metadata (client, refbuf->associated);
                if (client_mp3->in_metadata)
                    break;
                written += ret;
                buf += remaining;
                len -= remaining;
                /* limit how much mp3 we send if using small intervals */
                if (len > client_mp3->interval)
                    len = client_mp3->interval;
            }
        }
        /* write any mp3, maybe after the metadata block */
        if (len)
        {
            ret = client_send_bytes (client, buf, len);

            if (ret > 0)
            {
                client_mp3->since_meta_block += ret;
                client->pos += ret;
            }
            if (ret < (int)len)
                break;
            written += ret;
        }
        ret = 0;
    } while (0);

    if (ret > 0)
        written += ret;
    return written;
}

static void format_mp3_free_plugin(format_plugin_t *self)
{
    /* free the plugin instance */
    mp3_state *state = self->_state;

    if (state->seg) {
        mp3_seg_destroy((mp3_seg_state_t *)state->seg);
        state->seg = NULL;
    }
    free(state->fmp4_acc);
    state->fmp4_acc = NULL;
    if (self->remux) {
        remux_destroy(self->remux);
        self->remux = NULL;
    }
    thread_mutex_destroy(&state->url_lock);
    free(self->charset);
    refbuf_release(state->metadata);
    refbuf_release(state->read_data);
    free(state);
    vorbis_comment_clear(&self->vc);
    free(self);

    global_lock();
    global.sources_legacy--;
    global_unlock();
}


/* This does the actual reading, making sure the read data is packaged in
 * blocks of 1400 bytes (near the common MTU size). This is because many
 * incoming streams come in small packets which could waste a lot of
 * bandwidth with many listeners due to headers and such like.
 */
static int complete_read(source_t *source)
{
    ssize_t bytes;
    format_plugin_t *format = source->format;
    mp3_state *source_mp3 = format->_state;
    char *buf;
    refbuf_t *refbuf;

#define REFBUF_SIZE 1400

    if (source_mp3->read_data == NULL)
    {
        source_mp3->read_data = refbuf_new (REFBUF_SIZE);
        source_mp3->read_count = 0;
    }
    buf = source_mp3->read_data->data + source_mp3->read_count;

    bytes = client_body_read(source->client, buf, REFBUF_SIZE-source_mp3->read_count);
    if (bytes < 0)
    {
        /* Why do we do this here (not source.c)? -- ph3-der-loewe, 2018-04-17 */
        if (client_body_eof(source->client))
        {
            refbuf_release (source_mp3->read_data);
            source_mp3->read_data = NULL;
        }
        return 0;
    }
    source_mp3->read_count += bytes;
    refbuf = source_mp3->read_data;
    refbuf->len = source_mp3->read_count;
    format->read_bytes += bytes;

    if (source_mp3->read_count < REFBUF_SIZE)
    {
        if (source_mp3->read_count == 0)
        {
            refbuf_release (source_mp3->read_data);
            source_mp3->read_data = NULL;
        }
        return 0;
    }
    return 1;
}


/* read an mp3 stream which does not have shoutcast style metadata */
static refbuf_t *mp3_get_no_meta (source_t *source)
{
    refbuf_t *refbuf;
    mp3_state *source_mp3 = source->format->_state;

    if (complete_read (source) == 0)
        return NULL;

    refbuf = source_mp3->read_data;
    source_mp3->read_data = NULL;

    if (source_mp3->update_metadata)
    {
        mp3_set_title (source);
        source_mp3->update_metadata = 0;
    }
    refbuf->associated = source_mp3->metadata;
    refbuf_addref (source_mp3->metadata);
    refbuf->sync_point = 1;
    if (source_mp3->is_aac)
        mp3_remux_tap(source, (const unsigned char *)refbuf->data, refbuf->len);
    else
        mp3_stream_tap(source, (const unsigned char *)refbuf->data, refbuf->len);
    return refbuf;
}


/* read mp3 data with inlined metadata from the source. Filter out the
 * metadata so that the mp3 data itself is store on the queue and the
 * metadata is is associated with it
 */
static refbuf_t *mp3_get_filter_meta(source_t *source)
{
    refbuf_t *refbuf;
    format_plugin_t *plugin = source->format;
    mp3_state *source_mp3 = plugin->_state;
    unsigned char *src;
    unsigned int bytes, mp3_block;

    if (complete_read (source) == 0)
        return NULL;

    refbuf = source_mp3->read_data;
    source_mp3->read_data = NULL;
    src = (unsigned char *)refbuf->data;

    if (source_mp3->update_metadata)
    {
        mp3_set_title (source);
        source_mp3->update_metadata = 0;
    }
    /* fill the buffer with the read data */
    bytes = source_mp3->read_count;
    refbuf->len = 0;
    while (bytes > 0)
    {
        unsigned int metadata_remaining;

        mp3_block = source_mp3->inline_metadata_interval - source_mp3->offset;

        /* is there only enough to account for mp3 data */
        if (bytes <= mp3_block)
        {
            refbuf->len += bytes;
            source_mp3->offset += bytes;
            break;
        }
        /* we have enough data to get to the metadata
         * block, but only transfer upto it */
        if (mp3_block)
        {
            src += mp3_block;
            bytes -= mp3_block;
            refbuf->len += mp3_block;
            source_mp3->offset += mp3_block;
            continue;
        }

        /* process the inline metadata, len == 0 indicates not seen any yet */
        if (source_mp3->build_metadata_len == 0)
        {
            memset (source_mp3->build_metadata, 0,
                    sizeof (source_mp3->build_metadata));
            source_mp3->build_metadata_offset = 0;
            source_mp3->build_metadata_len = 1 + (*src * 16);
        }

        /* do we have all of the metatdata block */
        metadata_remaining = source_mp3->build_metadata_len -
            source_mp3->build_metadata_offset;
        if (bytes < metadata_remaining)
        {
            memcpy (source_mp3->build_metadata +
                    source_mp3->build_metadata_offset, src, bytes);
            source_mp3->build_metadata_offset += bytes;
            break;
        }
        /* copy all bytes except the last one, that way we
         * know a null byte terminates the message */
        memcpy (source_mp3->build_metadata + source_mp3->build_metadata_offset,
                src, metadata_remaining-1);

        /* overwrite metadata in the buffer */
        bytes -= metadata_remaining;
        memmove (src, src+metadata_remaining, bytes);

        /* assign metadata if it's greater than 1 byte, and the text has changed */
        if (source_mp3->build_metadata_len > 1 &&
                strcmp (source_mp3->build_metadata+1, source_mp3->metadata->data+1) != 0)
        {
            refbuf_t *meta = refbuf_new (source_mp3->build_metadata_len);
            memcpy (meta->data, source_mp3->build_metadata,
                    source_mp3->build_metadata_len);

            ICECAST_LOG_DEBUG("shoutcast metadata %.*s", 4080, meta->data+1);
            if (strncmp (meta->data+1, "StreamTitle=", 12) == 0)
            {
                filter_shoutcast_metadata (source, source_mp3->build_metadata,
                        source_mp3->build_metadata_len, true);
                refbuf_release (source_mp3->metadata);
                source_mp3->metadata = meta;
                source_mp3->inline_url = strstr (meta->data+1, "StreamUrl='");
            }
            else
            {
                ICECAST_LOG_ERROR("Incorrect metadata format, ending stream");
                source->running = 0;
                refbuf_release (refbuf);
                refbuf_release (meta);
                return NULL;
            }
        }
        source_mp3->offset = 0;
        source_mp3->build_metadata_len = 0;
    }
    /* the data we have just read may of just been metadata */
    if (refbuf->len == 0)
    {
        refbuf_release (refbuf);
        return NULL;
    }
    refbuf->associated = source_mp3->metadata;
    refbuf_addref (source_mp3->metadata);
    refbuf->sync_point = 1;
    if (source_mp3->is_aac)
        mp3_remux_tap(source, (const unsigned char *)refbuf->data, refbuf->len);
    else
        mp3_stream_tap(source, (const unsigned char *)refbuf->data, refbuf->len);

    return refbuf;
}


static int format_mp3_create_client_data(source_t *source, client_t *client)
{
    mp3_client_data *client_mp3 = calloc(1, sizeof(mp3_client_data));
    mp3_state *source_mp3 = source->format->_state;
    const char *metadata;
    /* the +-2 is for overwriting the last set of \r\n */
    unsigned remaining = 4096 - client->refbuf->len + 2;
    char *ptr = client->refbuf->data + client->refbuf->len - 2;
    int bytes;
    const char *useragent;

    if (client_mp3 == NULL)
        return -1;

    /* hack for flash player, it wants a length.  It has also been reported that the useragent
     * appears as MSIE if run in internet explorer */
    useragent = httpp_getvar (client->parser, "user-agent");
    if (httpp_getvar(client->parser, "x-flash-version") ||
            (useragent && strstr(useragent, "MSIE")))
    {
        bytes = snprintf (ptr, remaining, "Content-Length: 221183499\r\n");
        remaining -= bytes;
        ptr += bytes;
    }

    client->format_data = client_mp3;
    client->free_client_data = free_mp3_client_data;
    metadata = httpp_getvar(client->parser, "icy-metadata");
    if (metadata && atoi(metadata))
    {
        if (source_mp3->interval >= 0)
            client_mp3->interval = source_mp3->interval;
        else
            client_mp3->interval = ICY_METADATA_INTERVAL;
        if (client_mp3->interval)
        {
            bytes = snprintf (ptr, remaining, "icy-metaint:%u\r\n",
                    client_mp3->interval);
            if (bytes > 0)
            {
                remaining -= bytes;
                ptr += bytes;
            }
        }
    }
    bytes = snprintf (ptr, remaining, "\r\n");
    remaining -= bytes;
    ptr += bytes;

    client->refbuf->len = 4096 - remaining;

    return 0;
}


static void free_mp3_client_data (client_t *client)
{
    free (client->format_data);
    client->format_data = NULL;
}


static void write_mp3_to_file (source_t *source, refbuf_t *refbuf)
{
    source_write_dumpfile(source, refbuf->data, refbuf->len);
}

