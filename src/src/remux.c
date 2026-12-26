/* Icecast generic remuxer: HLS/DASH presentation for classic streams.
 *
 * The classic source handler taps its already decoded/encoded packets into a
 * remux_stream.  The remuxer builds the HLS/DASH container chosen for the
 * codec (fMP4 or WebM) and publishes init + segments under the well known
 * URLs (hls.m3u8, master.m3u8, manifest.mpd, init.mp4/seg-N.m4s for fMP4,
 * init.webm/chunk-N.webm for WebM).  The classic stream remains untouched.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#ifdef HAVE_STRINGS_H
# include <strings.h>
#endif

#include "common/thread/thread.h"
#include "common/avl/avl.h"

#include "global.h"
#include "refbuf.h"
#include "source.h"
#include "client.h"
#include "connection.h"
#include "fserve.h"
#include "util.h"
#include "stats.h"
#include "format.h"
#include "common/httpp/httpp.h"
#include "logging.h"

#include "remux.h"
#include "remux_mux.h"

#define CATMODULE "remux"

#define REMUX_TARGET_FMP4  1
#define REMUX_TARGET_WEBM  2
#define REMUX_SEGMENT_WINDOW 12

/* ------------------------------------------------------------------------- */
/* Small dynamic byte buffer                                                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
    int err;
} rbuf_t;

static int rbuf_reserve(rbuf_t *b, size_t extra)
{
    size_t need, ncap;
    unsigned char *nd;
    if (b->err)
        return -1;
    if (extra > SIZE_MAX - b->len) {
        b->err = 1;
        return -1;
    }
    need = b->len + extra;
    if (need <= b->cap)
        return 0;
    ncap = b->cap ? b->cap : 4096;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            b->err = 1;
            return -1;
        }
        ncap *= 2;
    }
    nd = realloc(b->data, ncap);
    if (!nd) {
        b->err = 1;
        return -1;
    }
    b->data = nd;
    b->cap = ncap;
    return 0;
}

static int rbuf_put(rbuf_t *b, const void *src, size_t n)
{
    if (n == 0)
        return 0;
    if (rbuf_reserve(b, n) < 0)
        return -1;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Remux state                                                               */
/* ------------------------------------------------------------------------- */

typedef struct rm_segment_tag {
    struct rm_segment_tag *next;
    uint64_t seq;
    uint64_t tfdt;            /* fMP4: track ticks, WebM: ms (epoch-relative) */
    uint64_t duration_ts;     /* fMP4: ticks, WebM: ms */
    double duration;          /* seconds */
    int discontinuity;
    unsigned char *data;
    size_t len;
} rm_segment_t;

struct remux_stream {
    mutex_t lock;
    int target;
    int codec;
    unsigned int protocols;
    uint32_t timescale;       /* fMP4: samplerate; WebM: 1000 */
    unsigned int samplerate;
    unsigned int channels;
    unsigned int bits;
    uint32_t bitrate;
    char codec_str[40];

    struct rm_fmp4 *fm;
    struct rm_webm *wm;

    unsigned char *init;
    size_t init_len;
    int have_init;

    rm_segment_t *seg_head;
    rm_segment_t *seg_tail;
    unsigned int seg_count;
    uint64_t next_seq;
    uint64_t next_tfdt;

    uint64_t epoch_ts;          /* duration of previous epochs (timescale) */
    uint64_t current_epoch_ts;
    unsigned int period_index;
    unsigned int discontinuity_seq;
    int pending_discontinuity;
    time_t created_at;

    /* WebM cluster assembly */
    unsigned char *wm_cur;
    size_t wm_cur_len;
    size_t wm_cur_cap;
    uint64_t wm_seg_start_ms;
    uint64_t wm_prev_end_ms;
    int wm_started;

    /* Vorbis: previous packet is held back until the next blocksize is known */
    unsigned char *vp_prev;
    int vp_prev_len;
    int vp_prev_cap;
    int vp_prev_bs;
    uint64_t vp_end_samples;
    int vp_have;

    /* Opus / generic WebM granule accounting (48 kHz samples) */
    uint64_t wm_granule;

    /* ADTS framer carry buffer */
    unsigned char *adts_acc;
    size_t adts_len;
    size_t adts_cap;
    uint32_t aac_frame_samples;
};

static uint32_t rd32be(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t rd32le(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void rm_iso8601(time_t value, char *buf, size_t len)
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

/* ------------------------------------------------------------------------- */
/* Segment ring / manifests                                                  */
/* ------------------------------------------------------------------------- */

static void remux_clear_segments_locked(struct remux_stream *rs)
{
    while (rs->seg_head) {
        rm_segment_t *seg = rs->seg_head;
        rs->seg_head = seg->next;
        free(seg->data);
        free(seg);
    }
    rs->seg_tail = NULL;
    rs->seg_count = 0;
}

static int remux_emit_segment_locked(struct remux_stream *rs, const unsigned char *data,
                                     size_t len, uint64_t tfdt, uint64_t duration_ts,
                                     double duration)
{
    rm_segment_t *seg;

    if (data == NULL || len == 0)
        return 0;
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
    seg->seq = rs->next_seq++;
    seg->tfdt = tfdt;
    seg->duration_ts = duration_ts;
    seg->duration = duration;
    seg->discontinuity = rs->pending_discontinuity;
    rs->pending_discontinuity = 0;

    if (rs->seg_tail)
        rs->seg_tail->next = seg;
    else
        rs->seg_head = seg;
    rs->seg_tail = seg;
    rs->seg_count++;
    while (rs->seg_count > REMUX_SEGMENT_WINDOW) {
        rm_segment_t *old = rs->seg_head;
        rs->seg_head = old->next;
        free(old->data);
        free(old);
        rs->seg_count--;
    }
    rs->current_epoch_ts += duration_ts;
    rs->next_tfdt = tfdt + duration_ts;
    return 0;
}

static int remux_appendf(char **buf, size_t *len, size_t cap, const char *fmt, ...)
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

static int rs_is_webm(const struct remux_stream *rs)
{
    return rs->target == REMUX_TARGET_WEBM;
}

static const char *rs_init_name(const struct remux_stream *rs)
{
    return rs_is_webm(rs) ? "init.webm" : "init.mp4";
}

static char *remux_build_hls_locked(struct remux_stream *rs, size_t *out_len)
{
    const size_t cap = 8192 + REMUX_SEGMENT_WINDOW * 160;
    char *body = malloc(cap);
    size_t len = 0;
    unsigned int target = 2;
    double max_dur = 0.0;
    rm_segment_t *seg;

    if (!body)
        return NULL;
    for (seg = rs->seg_head; seg; seg = seg->next) {
        if (seg->duration > max_dur)
            max_dur = seg->duration;
    }
    if (max_dur > 0.0)
        target = (unsigned int)(max_dur + 0.999);
    if (target < 1)
        target = 1;

    if (remux_appendf(&body, &len, cap, "#EXTM3U\n") < 0 ||
        remux_appendf(&body, &len, cap, "#EXT-X-VERSION:7\n") < 0 ||
        remux_appendf(&body, &len, cap, "#EXT-X-TARGETDURATION:%u\n", target) < 0 ||
        remux_appendf(&body, &len, cap, "#EXT-X-MEDIA-SEQUENCE:%llu\n",
                      (unsigned long long)(rs->seg_head ? rs->seg_head->seq : rs->next_seq)) < 0) {
        free(body);
        return NULL;
    }
    if (rs->discontinuity_seq > 1) {
        if (remux_appendf(&body, &len, cap, "#EXT-X-DISCONTINUITY-SEQUENCE:%u\n",
                          rs->discontinuity_seq - 1) < 0) {
            free(body);
            return NULL;
        }
    }
    if (remux_appendf(&body, &len, cap, "#EXT-X-INDEPENDENT-SEGMENTS\n") < 0 ||
        remux_appendf(&body, &len, cap, "#EXT-X-MAP:URI=\"%s\"\n", rs_init_name(rs)) < 0) {
        free(body);
        return NULL;
    }
    for (seg = rs->seg_head; seg; seg = seg->next) {
        if (seg->discontinuity &&
            remux_appendf(&body, &len, cap, "#EXT-X-DISCONTINUITY\n") < 0) {
            free(body);
            return NULL;
        }
        if (remux_appendf(&body, &len, cap, "#EXTINF:%.3f,\n", seg->duration) < 0 ||
            remux_appendf(&body, &len, cap, rs_is_webm(rs) ? "chunk-%llu.webm\n" : "seg-%llu.m4s\n",
                          (unsigned long long)seg->seq) < 0) {
            free(body);
            return NULL;
        }
    }
    *out_len = len;
    return body;
}

static char *remux_build_master_locked(struct remux_stream *rs, size_t *out_len)
{
    const size_t cap = 1024;
    char *body = malloc(cap);
    size_t len = 0;

    if (!body)
        return NULL;
    if (remux_appendf(&body, &len, cap,
                      "#EXTM3U\n"
                      "#EXT-X-VERSION:7\n"
                      "#EXT-X-INDEPENDENT-SEGMENTS\n"
                      "#EXT-X-STREAM-INF:BANDWIDTH=%u,CODECS=\"%s\"\n"
                      "hls.m3u8\n",
                      rs->bitrate, rs->codec_str) < 0) {
        free(body);
        return NULL;
    }
    *out_len = len;
    return body;
}

static char *remux_build_dash_locked(struct remux_stream *rs, size_t *out_len)
{
    const size_t cap = 8192 + REMUX_SEGMENT_WINDOW * 192;
    char *body = malloc(cap);
    size_t len = 0;
    char available[64], published[64];
    rm_segment_t *seg;
    uint32_t timescale = rs->timescale ? rs->timescale : 48000;
    unsigned int channels = rs->channels ? rs->channels : 2;
    unsigned long long start_ms =
        (unsigned long long)((rs->epoch_ts * 1000ULL) / (uint64_t)timescale);
    const char *mime = rs_is_webm(rs) ? "audio/webm" : "audio/mp4";
    const char *media = rs_is_webm(rs) ? "chunk-$Number$.webm" : "seg-$Number$.m4s";

    if (!body)
        return NULL;
    rm_iso8601(rs->created_at, available, sizeof(available));
    rm_iso8601(time(NULL), published, sizeof(published));

    if (remux_appendf(&body, &len, cap,
                      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                      "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" "
                      "profiles=\"urn:mpeg:dash:profile:isoff-live:2011\" "
                      "type=\"dynamic\" minimumUpdatePeriod=\"PT2S\" "
                      "availabilityStartTime=\"%s\" publishTime=\"%s\" "
                      "timeShiftBufferDepth=\"PT30S\" suggestedPresentationDelay=\"PT6S\" "
                      "minBufferTime=\"PT2S\">\n"
                      "<Period id=\"p%u\" start=\"PT%llu.%03lluS\">\n"
                      "<AdaptationSet id=\"0\" contentType=\"audio\" "
                      "mimeType=\"%s\" segmentAlignment=\"true\" subsegmentAlignment=\"true\" "
                      "startWithSAP=\"1\" subsegmentStartsWithSAP=\"1\" bitstreamSwitching=\"true\" "
                      "codecs=\"%s\" audioSamplingRate=\"%u\">\n"
                      "<Representation id=\"audio\" mimeType=\"%s\" bandwidth=\"%u\" "
                      "codecs=\"%s\" audioSamplingRate=\"%u\">\n"
                      "<AudioChannelConfiguration schemeIdUri=\"urn:mpeg:dash:23003:3:"
                      "audio_channel_configuration:2011\" value=\"%u\"/>\n"
                      "<SegmentTemplate timescale=\"%u\" initialization=\"%s\" "
                      "media=\"%s\" startNumber=\"%llu\">\n"
                      "<SegmentTimeline>\n",
                      available, published, rs->period_index,
                      start_ms / 1000ULL, start_ms % 1000ULL,
                      mime, rs->codec_str, rs->samplerate,
                      mime, rs->bitrate, rs->codec_str, rs->samplerate,
                      channels, timescale, rs_init_name(rs), media,
                      (unsigned long long)(rs->seg_head ? rs->seg_head->seq : rs->next_seq)) < 0) {
        free(body);
        return NULL;
    }
    for (seg = rs->seg_head; seg; seg = seg->next) {
        if (remux_appendf(&body, &len, cap, "<S t=\"%llu\" d=\"%llu\" r=\"0\"/>\n",
                          (unsigned long long)seg->tfdt,
                          (unsigned long long)seg->duration_ts) < 0) {
            free(body);
            return NULL;
        }
    }
    if (remux_appendf(&body, &len, cap,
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

/* ------------------------------------------------------------------------- */
/* HTTP response helpers (same behaviour as the fMP4 endpoints)              */
/* ------------------------------------------------------------------------- */

static int remux_parse_range(const char *range, size_t total, size_t *out_start, size_t *out_len)
{
    unsigned long long first = 0, last = 0;
    int has_first = 0, has_last = 0;
    const char *p;
    size_t start, len;

    if (!range || total == 0)
        return 0;
    if (tolower((unsigned char)range[0]) != 'b' || tolower((unsigned char)range[1]) != 'y' ||
        tolower((unsigned char)range[2]) != 't' || tolower((unsigned char)range[3]) != 'e' ||
        tolower((unsigned char)range[4]) != 's' || range[5] != '=')
        return 0;
    p = range + 6;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-') {
        p++;
        if (!isdigit((unsigned char)*p)) return 0;
        while (isdigit((unsigned char)*p)) {
            last = last * 10 + (unsigned long long)(*p - '0');
            if (last > (unsigned long long)total) last = (unsigned long long)total;
            has_last = 1;
            p++;
        }
        if (!has_last || last == 0) return 0;
        start = (last >= total) ? 0 : (size_t)(total - last);
        len = total - start;
    } else {
        if (!isdigit((unsigned char)*p)) return 0;
        while (isdigit((unsigned char)*p)) {
            first = first * 10 + (unsigned long long)(*p - '0');
            if (first > (unsigned long long)total) first = (unsigned long long)total + 1;
            has_first = 1;
            p++;
        }
        if (!has_first || *p != '-') return 0;
        p++;
        if (isdigit((unsigned char)*p)) {
            while (isdigit((unsigned char)*p)) {
                last = last * 10 + (unsigned long long)(*p - '0');
                if (last > (unsigned long long)total) last = (unsigned long long)total;
                has_last = 1;
                p++;
            }
        }
        while (*p == ' ' || *p == '\t') p++;
        if (*p != 0) return 0;
        if (first >= total) return 0;
        start = (size_t)first;
        len = has_last ? (size_t)(last - first + 1) : total - start;
        if (has_last && last < first) return 0;
    }
    *out_start = start;
    *out_len = len;
    return 1;
}

static int remux_send_buffer(client_t *client, const char *contenttype,
                             const unsigned char *body, size_t body_len, int head_only)
{
    refbuf_t *refbuf;
    size_t cap, start = 0, send_len = body_len, body_off = 0;
    ssize_t header_len;
    int extra, status = 200;
    char range_line[96];
    const char *range = httpp_getvar(client->parser, "range");

    range_line[0] = 0;
    if (range && remux_parse_range(range, body_len, &start, &send_len)) {
        status = 206;
        body_off = start;
        snprintf(range_line, sizeof(range_line), "Content-Range: bytes %zu-%zu/%zu\r\n",
                 start, start + send_len - 1, body_len);
    }
    if (head_only) {
        cap = 4096;
    } else {
        if (send_len > UINT32_MAX - 4096)
            return -1;
        cap = send_len + 4096;
    }
    refbuf = refbuf_new((unsigned int)cap);
    if (!refbuf) return -1;
    header_len = util_http_build_header(refbuf->data, cap, 0, 0, status, NULL,
                                        contenttype, NULL, NULL, NULL, client);
    if (header_len <= 0) { refbuf_release(refbuf); return -1; }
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
    return fserve_add_client(client, NULL);
}

static int remux_send_error(client_t *client, int status, const char *message, int head_only)
{
    char body[256];
    int n, extra;
    refbuf_t *refbuf;
    ssize_t header_len;

    n = snprintf(body, sizeof(body), "%s\n", message ? message : "error");
    if (n <= 0) n = 1;
    refbuf = refbuf_new(4096 + (unsigned int)n);
    if (!refbuf) return -1;
    header_len = util_http_build_header(refbuf->data, 4096 + (size_t)n, 0, 0,
                                        status, NULL, "text/plain", "utf-8",
                                        NULL, NULL, client);
    if (header_len <= 0) { refbuf_release(refbuf); return -1; }
    extra = snprintf(refbuf->data + header_len, 4096 + (size_t)n - (size_t)header_len,
                     "Content-Length: %d\r\n"
                     "Access-Control-Allow-Origin: *\r\n\r\n", n);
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

/* ------------------------------------------------------------------------- */
/* Protocol header / stats                                                   */
/* ------------------------------------------------------------------------- */

unsigned int remux_source_protocols(source_t *source, char *names, size_t names_len)
{
    const char *value = NULL;
    unsigned int bits = 0;
    const char *p;

    if (names && names_len)
        names[0] = 0;
    if (source && source->parser)
        value = httpp_getvar(source->parser, "ice-protocols");
    if (value) {
        p = value;
        while (p && *p) {
            const char *start;
            size_t len;
            while (*p == ',' || *p == ' ' || *p == '\t') p++;
            start = p;
            while (*p && *p != ',' && *p != ' ' && *p != '\t') p++;
            len = (size_t)(p - start);
            if (len == 7 && !strncasecmp(start, "classic", 7)) bits |= REMUX_PROTOCOL_CLASSIC;
            else if (len == 3 && !strncasecmp(start, "hls", 3)) bits |= REMUX_PROTOCOL_HLS;
            else if (len == 4 && !strncasecmp(start, "dash", 4)) bits |= REMUX_PROTOCOL_DASH;
        }
    }
    if (bits == 0)
        bits = REMUX_PROTOCOL_CLASSIC;
    if (names && names_len) {
        size_t n = 0;
        if (bits & REMUX_PROTOCOL_CLASSIC)
            n += (size_t)snprintf(names + n, names_len - n, "%sclassic", n ? "," : "");
        if ((bits & REMUX_PROTOCOL_HLS) && n < names_len)
            n += (size_t)snprintf(names + n, names_len - n, "%shls", n ? "," : "");
        if ((bits & REMUX_PROTOCOL_DASH) && n < names_len)
            n += (size_t)snprintf(names + n, names_len - n, "%sdash", n ? "," : "");
    }
    return bits;
}

static void remux_publish_protocols(source_t *source, unsigned int bits)
{
    char names[48];
    remux_source_protocols(source, names, sizeof(names));
    if (source) {
        /* names was built from the parser; rebuild from the effective bits */
        size_t n = 0;
        names[0] = 0;
        if (bits & REMUX_PROTOCOL_CLASSIC)
            n += (size_t)snprintf(names + n, sizeof(names) - n, "%sclassic", n ? "," : "");
        if ((bits & REMUX_PROTOCOL_HLS) && n < sizeof(names))
            n += (size_t)snprintf(names + n, sizeof(names) - n, "%shls", n ? "," : "");
        if ((bits & REMUX_PROTOCOL_DASH) && n < sizeof(names))
            n += (size_t)snprintf(names + n, sizeof(names) - n, "%sdash", n ? "," : "");
        if (n == 0)
            snprintf(names, sizeof(names), "classic");
        stats_event(source->mount, "mp4_protocols", names);
        stats_event(source->mount, "mp4_ready", "1");
        stats_event(source->mount, "hls_listeners", "0");
        stats_event(source->mount, "dash_listeners", "0");
    }
}

static uint32_t source_bitrate_bps(source_t *source, uint32_t fallback)
{
    const char *v;
    if (source && source->parser && (v = httpp_getvar(source->parser, "ice-bitrate")) != NULL) {
        long k = strtol(v, NULL, 10);
        if (k > 0)
            return (uint32_t)k * 1000u;
    }
    return fallback;
}

/* ------------------------------------------------------------------------- */
/* Stream creation                                                           */
/* ------------------------------------------------------------------------- */

static struct remux_stream *remux_alloc(format_plugin_t *plugin, source_t *source,
                                        int target, int codec)
{
    struct remux_stream *rs;
    unsigned int bits;

    if (plugin == NULL || source == NULL)
        return NULL;
    if (plugin->remux != NULL)
        return (struct remux_stream *)plugin->remux;
    bits = remux_source_protocols(source, NULL, 0);
    if (!(bits & (REMUX_PROTOCOL_HLS | REMUX_PROTOCOL_DASH)))
        return NULL;
    rs = calloc(1, sizeof(*rs));
    if (!rs)
        return NULL;
    thread_mutex_create(&rs->lock);
    rs->target = target;
    rs->codec = codec;
    rs->protocols = bits;
    rs->next_seq = 1;
    rs->created_at = time(NULL);
    plugin->remux = rs;
    return rs;
}

static void remux_finish_open(struct remux_stream *rs, source_t *source)
{
    /* Drain the initialization segment from the muxer. */
    rbuf_t init = {0};
    unsigned char tmp[65536];
    int n;
    if (rs->fm) {
        while ((n = rm_fmp4_drain(rs->fm, tmp, (int)sizeof(tmp))) > 0)
            rbuf_put(&init, tmp, (size_t)n);
    } else if (rs->wm) {
        while ((n = rm_webm_drain(rs->wm, tmp, (int)sizeof(tmp))) > 0)
            rbuf_put(&init, tmp, (size_t)n);
    }
    if (init.err || init.len == 0) {
        free(init.data);
        ICECAST_LOG_ERROR("remuxer: could not build init segment for %#H", source ? source->mount : "?");
        return;
    }
    rs->init = init.data;
    rs->init_len = init.len;
    rs->have_init = 1;
    remux_publish_protocols(source, rs->protocols);
    ICECAST_LOG_INFO("remuxer ready for %#H: codec %d -> %s (%s, %u Hz, %u ch, %u bit/s)",
                     source->mount, rs->codec,
                     rs->target == REMUX_TARGET_FMP4 ? "fMP4" : "WebM",
                     rs->codec_str, rs->samplerate, rs->channels, rs->bitrate);
}

/* Parses an AudioSpecificConfig; returns 0 on success. */
static int parse_asc(const unsigned char *asc, int asc_len, int *aot_orig, int *aot_core,
                     uint32_t *out_rate, unsigned *channels, uint32_t *frame_samples)
{
    static const uint32_t sr_tab[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                         22050, 16000, 12000, 11025, 8000, 7350 };
    int bitpos = 0;
    int total = asc_len * 8;
    int aot, sf, chan, aot2 = 0;
    uint32_t rate, ext_rate = 0;
    int frame_flag = 0;

#define ASC_READ(nb) ({ int _v = 0, _i; for (_i = 0; _i < (nb); _i++) { if (bitpos >= total) return -1; _v = (_v << 1) | ((asc[bitpos >> 3] >> (7 - (bitpos & 7))) & 1); bitpos++; } _v; })
    if (asc == NULL || asc_len < 2)
        return -1;
    aot = ASC_READ(5);
    if (aot == 31)
        aot = 32 + ASC_READ(6);
    sf = ASC_READ(4);
    if (sf == 15) {
        rate = 0;
        rate = (uint32_t)ASC_READ(24);
    } else if (sf >= 0 && sf < 13) {
        rate = sr_tab[sf];
    } else {
        return -1;
    }
    chan = ASC_READ(4);
    if (rate == 0)
        return -1;
    *aot_orig = aot;
    *frame_samples = 1024;
    if (aot == 5 || aot == 29) {
        int esf = ASC_READ(4);
        if (esf == 15) {
            ext_rate = 0;
            ext_rate = (uint32_t)ASC_READ(24);
        } else if (esf >= 0 && esf < 13) {
            ext_rate = sr_tab[esf];
        }
        if (ext_rate == 0)
            return -1;
        aot2 = ASC_READ(5);
        if (aot2 == 31)
            aot2 = 32 + ASC_READ(6);
        if (aot2 == 5 || aot2 == 29)
            return -1;
        frame_flag = ASC_READ(1);
        if (bitpos + 2 <= total) {
            bitpos += 2; /* dependsOnCoreCoder, extensionFlag */
        }
        *frame_samples = (uint32_t)((frame_flag ? 960ULL : 1024ULL) * ext_rate / rate);
        *out_rate = ext_rate;
    } else {
        if (aot == 42) {
            /* xHE-AAC: USAC config is more complex; not used by the classic
               remux path, keep sane defaults. */
            *frame_samples = 2048;
        } else {
            if (bitpos + 3 <= total) {
                frame_flag = ASC_READ(1);
                bitpos += 2;
            }
            *frame_samples = frame_flag ? 960 : 1024;
        }
        *out_rate = rate;
    }
#undef ASC_READ
    *aot_core = aot2;
    if (chan == 1) *channels = 1;
    else if (chan >= 2 && chan <= 7) *channels = (unsigned)chan;
    else *channels = 2;
    if (aot == 29 && *channels == 1)
        *channels = 2;
    return 0;
}

struct remux_stream *remux_open_opus(format_plugin_t *plugin, source_t *source,
                                     const unsigned char *opus_head, int head_len)
{
    struct remux_stream *rs;
    int channels;
    const char *cont;
    int target;

    if (plugin == NULL || plugin->remux != NULL || opus_head == NULL || head_len < 19 ||
        memcmp(opus_head, "OpusHead", 8) != 0)
        return NULL;
    channels = opus_head[9];
    if (channels < 1)
        return NULL;
    cont = httpp_getvar(source->parser, "x-butt-opus-container");
    target = (cont && !strncasecmp(cont, "webm", 4)) ? REMUX_TARGET_WEBM : REMUX_TARGET_FMP4;
    rs = remux_alloc(plugin, source, target, RM_CODEC_OPUS);
    if (!rs)
        return NULL;
    rs->samplerate = 48000;
    rs->channels = (unsigned)channels;
    rs->bitrate = source_bitrate_bps(source, 128000);
    rs->timescale = target == REMUX_TARGET_WEBM ? 1000 : 48000;
    snprintf(rs->codec_str, sizeof(rs->codec_str), "%s",
             target == REMUX_TARGET_WEBM ? "opus" : "Opus");
    if (target == REMUX_TARGET_WEBM)
        rs->wm = rm_webm_create_opus(48000, channels, opus_head, head_len);
    else
        rs->fm = rm_fmp4_create_opus(48000, channels, 960, opus_head, head_len);
    if (!rs->wm && !rs->fm) {
        plugin->remux = NULL;
        remux_destroy(rs);
        return NULL;
    }
    remux_finish_open(rs, source);
    return rs;
}

struct remux_stream *remux_open_vorbis(format_plugin_t *plugin, source_t *source,
                                       const unsigned char *ident, int ident_len,
                                       const unsigned char *comment, int comment_len,
                                       const unsigned char *setup, int setup_len,
                                       unsigned channels, uint32_t rate, uint32_t bitrate)
{
    struct remux_stream *rs;

    if (plugin == NULL || plugin->remux != NULL || ident == NULL || comment == NULL ||
        setup == NULL || channels < 1 || rate == 0)
        return NULL;
    rs = remux_alloc(plugin, source, REMUX_TARGET_WEBM, RM_CODEC_VORBIS);
    if (!rs)
        return NULL;
    rs->samplerate = rate;
    rs->channels = channels;
    rs->timescale = 1000;
    rs->bitrate = source_bitrate_bps(source, bitrate ? bitrate : 128000);
    snprintf(rs->codec_str, sizeof(rs->codec_str), "vorbis");
    rs->wm = rm_webm_create_vorbis(rate, (int)channels, ident, ident_len, comment, comment_len,
                                   setup, setup_len);
    if (!rs->wm) {
        plugin->remux = NULL;
        remux_destroy(rs);
        return NULL;
    }
    remux_finish_open(rs, source);
    return rs;
}

struct remux_stream *remux_open_flac(format_plugin_t *plugin, source_t *source,
                                     const unsigned char *streaminfo, int si_len)
{
    struct remux_stream *rs;
    uint32_t sr;
    unsigned channels, bps;

    if (plugin == NULL || plugin->remux != NULL || streaminfo == NULL || si_len != 34)
        return NULL;
    sr = ((uint32_t)streaminfo[10] << 12) | ((uint32_t)streaminfo[11] << 4) |
         ((uint32_t)streaminfo[12] >> 4);
    channels = (unsigned)(((streaminfo[12] >> 1) & 0x07) + 1);
    bps = (unsigned)((((streaminfo[12] & 0x01) << 4) | ((streaminfo[13] >> 4) & 0x0f)) + 1);
    if (sr == 0 || channels < 1)
        return NULL;
    rs = remux_alloc(plugin, source, REMUX_TARGET_FMP4, RM_CODEC_FLAC);
    if (!rs)
        return NULL;
    rs->samplerate = sr;
    rs->channels = channels;
    rs->bits = bps;
    rs->timescale = sr;
    rs->bitrate = source_bitrate_bps(source, sr * channels * bps);
    snprintf(rs->codec_str, sizeof(rs->codec_str), "fLaC");
    rs->fm = rm_fmp4_create_flac(sr, (int)channels, streaminfo, si_len);
    if (!rs->fm) {
        plugin->remux = NULL;
        remux_destroy(rs);
        return NULL;
    }
    remux_finish_open(rs, source);
    return rs;
}

struct remux_stream *remux_open_aac(format_plugin_t *plugin, source_t *source,
                                    const unsigned char *asc, int asc_len, uint32_t bitrate)
{
    struct remux_stream *rs;
    int aot_orig = 0, aot_core = 0;
    uint32_t rate = 0, frame_samples = 1024;
    unsigned channels = 2;

    if (plugin == NULL || plugin->remux != NULL || asc == NULL || asc_len < 2)
        return NULL;
    if (parse_asc(asc, asc_len, &aot_orig, &aot_core, &rate, &channels, &frame_samples) != 0)
        return NULL;
    rs = remux_alloc(plugin, source, REMUX_TARGET_FMP4, RM_CODEC_AAC);
    if (!rs)
        return NULL;
    rs->samplerate = rate;
    rs->channels = channels;
    rs->timescale = rate;
    rs->aac_frame_samples = frame_samples;
    rs->bitrate = source_bitrate_bps(source, bitrate ? bitrate : 128000);
    snprintf(rs->codec_str, sizeof(rs->codec_str), "mp4a.40.%d", aot_orig);
    rs->fm = rm_fmp4_create_aac(rate, (int)channels, frame_samples, asc, asc_len, rs->bitrate);
    if (!rs->fm) {
        plugin->remux = NULL;
        remux_destroy(rs);
        return NULL;
    }
    remux_finish_open(rs, source);
    ICECAST_LOG_INFO("remuxer AAC: ASC aot=%d core=%d rate=%u ch=%u frame=%u (%s)",
                     aot_orig, aot_core, rate, channels, frame_samples, rs->codec_str);
    return rs;
}

struct remux_stream *remux_open_aac_from_adts(format_plugin_t *plugin, source_t *source,
                                              const unsigned char *adts, int len)
{
    static const uint32_t sr_tab[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000,
                                         22050, 16000, 12000, 11025, 8000, 7350 };
    unsigned char asc[2];
    int profile, sf, chan, aot;
    uint32_t rate;

    if (adts == NULL || len < 7)
        return NULL;
    if (adts[0] != 0xFF || (adts[1] & 0xF6) != 0xF0)
        return NULL;
    profile = ((adts[2] >> 6) & 0x03) + 1; /* AAC LC = 2 */
    aot = profile;
    sf = (adts[2] >> 2) & 0x0F;
    chan = ((adts[2] & 0x01) << 2) | ((adts[3] >> 6) & 0x03);
    if (sf > 12)
        return NULL;
    rate = sr_tab[sf];
    asc[0] = (unsigned char)((aot << 3) | (sf >> 1));
    asc[1] = (unsigned char)(((sf & 1) << 7) | (chan << 3));
    (void)rate;
    return remux_open_aac(plugin, source, asc, 2, 128000);
}

struct remux_stream *remux_open_mp3(format_plugin_t *plugin, source_t *source,
                                    uint32_t samplerate, unsigned channels,
                                    uint32_t frame_samples)
{
    struct remux_stream *rs;

    if (plugin == NULL || plugin->remux != NULL || samplerate == 0 || channels < 1)
        return NULL;
    if (frame_samples == 0)
        frame_samples = (samplerate >= 32000) ? 1152 : 576;
    rs = remux_alloc(plugin, source, REMUX_TARGET_FMP4, RM_CODEC_MP3);
    if (!rs)
        return NULL;
    rs->samplerate = samplerate;
    rs->channels = channels;
    rs->timescale = samplerate;
    rs->aac_frame_samples = frame_samples;
    rs->bitrate = source_bitrate_bps(source, 128000);
    /* Same object type indication as rm_fmp4_create_mp3(): MPEG-1 Layer III
       (0x6B -> mp4a.6B) for >= 32 kHz, MPEG-2 Layer III (0x69 -> mp4a.69)
       for the low sampling frequencies. */
    snprintf(rs->codec_str, sizeof(rs->codec_str), "%s",
             samplerate <= 24000u ? "mp4a.69" : "mp4a.6B");
    rs->fm = rm_fmp4_create_mp3(samplerate, (int)channels, frame_samples, rs->bitrate);
    if (!rs->fm) {
        plugin->remux = NULL;
        remux_destroy(rs);
        return NULL;
    }
    remux_finish_open(rs, source);
    ICECAST_LOG_INFO("remuxer MP3: rate=%u ch=%u frame=%u (%s)",
                     samplerate, channels, frame_samples, rs->codec_str);
    return rs;
}

/* ------------------------------------------------------------------------- */
/* Packet parsing helpers                                                    */
/* ------------------------------------------------------------------------- */

static unsigned opus_packet_samples(const unsigned char *p, int len)
{
    unsigned toc, config, frame;
    int code, frames = 1;

    if (p == NULL || len < 1)
        return 0;
    toc = p[0];
    config = (toc >> 3) & 0x1F;
    if (config < 12) {
        static const unsigned silk[4] = { 480, 960, 1920, 2880 }; /* 10/20/40/60 ms */
        frame = silk[config & 3];
    } else if (config < 16) {
        frame = (config & 1) ? 960 : 480; /* Hybrid 10/20 ms */
    } else {
        static const unsigned celt[4] = { 120, 240, 480, 960 }; /* 2.5/5/10/20 ms */
        frame = celt[config & 3];
    }
    code = toc & 3;
    if (code == 1 || code == 2)
        frames = 2;
    else if (code == 3)
        frames = len > 1 ? (p[1] & 0x3F) : 0;
    if (frames < 1)
        frames = 1;
    return frame * (unsigned)frames;
}

static unsigned flac_frame_blocksize(const unsigned char *p, int len)
{
    unsigned v;
    int bs_code, utf8_len, off;

    if (p == NULL || len < 6)
        return 0;
    if (p[0] != 0xFF || (p[1] & 0xFE) != 0xF8)
        return 0;
    bs_code = (p[2] >> 4) & 0x0F;
    if (bs_code == 0)
        return 0;
    if (bs_code == 1)
        return 192;
    if (bs_code >= 2 && bs_code <= 5)
        return 576u << (bs_code - 2);
    if (bs_code >= 8)
        return 256u << (bs_code - 8);
    /* bs_code 6 or 7: UTF-8 coded frame/sample number at p[4] followed by
       8/16 bit block size - 1. */
    v = p[4];
    if (v < 0x80) utf8_len = 1;
    else if ((v & 0xE0) == 0xC0) utf8_len = 2;
    else if ((v & 0xF0) == 0xE0) utf8_len = 3;
    else if ((v & 0xF8) == 0xF0) utf8_len = 4;
    else if ((v & 0xFC) == 0xF8) utf8_len = 5;
    else if ((v & 0xFE) == 0xFC) utf8_len = 6;
    else utf8_len = 7;
    off = 4 + utf8_len;
    if (bs_code == 6) {
        if (off >= len)
            return 0;
        return (unsigned)p[off] + 1;
    }
    if (off + 1 >= len)
        return 0;
    return (((unsigned)p[off] << 8) | p[off + 1]) + 1;
}

/* ------------------------------------------------------------------------- */
/* WebM wrapper                                                              */
/* ------------------------------------------------------------------------- */

static int rs_webm_append_locked(struct remux_stream *rs, const unsigned char *data, size_t len)
{
    if (len == 0)
        return 0;
    if (rs->wm_cur_len + len > rs->wm_cur_cap) {
        size_t ncap = rs->wm_cur_cap ? rs->wm_cur_cap : 8192;
        unsigned char *nd;
        while (ncap < rs->wm_cur_len + len) {
            if (ncap > SIZE_MAX / 2)
                return -1;
            ncap *= 2;
        }
        nd = realloc(rs->wm_cur, ncap);
        if (!nd)
            return -1;
        rs->wm_cur = nd;
        rs->wm_cur_cap = ncap;
    }
    memcpy(rs->wm_cur + rs->wm_cur_len, data, len);
    rs->wm_cur_len += len;
    return 0;
}

static void rs_webm_add_locked(struct remux_stream *rs, const unsigned char *pkt, int len,
                               int64_t end_granule)
{
    unsigned char tmp[65536];
    int ret, n;
    int64_t old_tc, new_tc;

    if (!rs->wm || pkt == NULL || len <= 0)
        return;
    old_tc = rm_webm_last_tc_ms(rs->wm);
    ret = rm_webm_add_packet(rs->wm, pkt, len, end_granule);
    if (ret == 1)
        return;
    new_tc = rm_webm_last_tc_ms(rs->wm);
    if (ret == 2) {
        if (rs->wm_started && rs->wm_cur_len > 0) {
            uint64_t start = rs->wm_seg_start_ms;
            uint64_t dur = old_tc >= 0 && (uint64_t)old_tc >= start
                               ? (uint64_t)old_tc - start : 0;
            if (dur == 0)
                dur = 1;
            remux_emit_segment_locked(rs, rs->wm_cur, rs->wm_cur_len, start, dur,
                                      (double)dur / 1000.0);
            rs->wm_cur_len = 0;
        }
        rs->wm_seg_start_ms = old_tc < 0 ? 0 : (uint64_t)old_tc;
        rs->wm_started = 1;
    }
    while ((n = rm_webm_drain(rs->wm, tmp, (int)sizeof(tmp))) > 0)
        rs_webm_append_locked(rs, tmp, (size_t)n);
    rs->wm_prev_end_ms = new_tc < 0 ? 0 : (uint64_t)new_tc;
}

/* ------------------------------------------------------------------------- */
/* Feed functions                                                            */
/* ------------------------------------------------------------------------- */

static void rs_fmp4_add_locked(struct remux_stream *rs, const unsigned char *data, int len,
                              uint32_t dur)
{
    unsigned char tmp[65536];
    rbuf_t frag = {0};
    int n;

    if (!rs->fm || data == NULL || len <= 0)
        return;
    if (rm_fmp4_add_frame(rs->fm, data, len, dur, 1) != 0)
        return;
    while ((n = rm_fmp4_drain(rs->fm, tmp, (int)sizeof(tmp))) > 0)
        rbuf_put(&frag, tmp, (size_t)n);
    if (!frag.err && frag.len > 0) {
        uint64_t bt = rm_fmp4_last_frag_bt(rs->fm);
        uint32_t fd = rm_fmp4_last_frag_dur(rs->fm);
        remux_emit_segment_locked(rs, frag.data, frag.len, bt, fd,
                                  (double)fd / (double)rs->samplerate);
    }
    free(frag.data);
}

void remux_feed_opus(struct remux_stream *rs, const unsigned char *pkt, int len)
{
    unsigned dur;

    if (rs == NULL || rs->codec != RM_CODEC_OPUS || pkt == NULL || len <= 0)
        return;
    dur = opus_packet_samples(pkt, len);
    if (dur == 0)
        return;
    thread_mutex_lock(&rs->lock);
    if (rs->fm) {
        rs_fmp4_add_locked(rs, pkt, len, dur);
    } else if (rs->wm) {
        rs->wm_granule += dur;
        rs_webm_add_locked(rs, pkt, len, (int64_t)rs->wm_granule);
    }
    thread_mutex_unlock(&rs->lock);
}

void remux_feed_vorbis(struct remux_stream *rs, const unsigned char *pkt, int len, int blocksize)
{
    if (rs == NULL || rs->codec != RM_CODEC_VORBIS || rs->wm == NULL || pkt == NULL || len <= 0)
        return;
    if (blocksize <= 0)
        return;
    thread_mutex_lock(&rs->lock);
    if (!rs->vp_have) {
        unsigned char *nb = malloc((size_t)len);
        if (nb) {
            free(rs->vp_prev);
            rs->vp_prev = nb;
            rs->vp_prev_cap = len;
            memcpy(rs->vp_prev, pkt, (size_t)len);
            rs->vp_prev_len = len;
            rs->vp_prev_bs = blocksize;
            rs->vp_have = 1;
        }
    } else {
        unsigned dur = (unsigned)((rs->vp_prev_bs + blocksize) / 4);
        if (dur > 0) {
            rs->vp_end_samples += dur;
            rs_webm_add_locked(rs, rs->vp_prev, rs->vp_prev_len, (int64_t)rs->vp_end_samples);
        }
        if (len > rs->vp_prev_cap) {
            unsigned char *np = realloc(rs->vp_prev, (size_t)len);
            if (!np) {
                thread_mutex_unlock(&rs->lock);
                return;
            }
            rs->vp_prev = np;
            rs->vp_prev_cap = len;
        }
        memcpy(rs->vp_prev, pkt, (size_t)len);
        rs->vp_prev_len = len;
        rs->vp_prev_bs = blocksize;
    }
    thread_mutex_unlock(&rs->lock);
}

void remux_feed_flac(struct remux_stream *rs, const unsigned char *frame, int len)
{
    unsigned dur;

    if (rs == NULL || rs->codec != RM_CODEC_FLAC || rs->fm == NULL || frame == NULL || len <= 0)
        return;
    dur = flac_frame_blocksize(frame, len);
    if (dur == 0)
        return;
    thread_mutex_lock(&rs->lock);
    rs_fmp4_add_locked(rs, frame, len, dur);
    thread_mutex_unlock(&rs->lock);
}

void remux_feed_adts(struct remux_stream *rs, const unsigned char *data, int len)
{
    size_t off = 0;

    if (rs == NULL || rs->codec != RM_CODEC_AAC || rs->fm == NULL || data == NULL || len <= 0)
        return;
    thread_mutex_lock(&rs->lock);
    if (rs->adts_len + (size_t)len > rs->adts_cap) {
        size_t ncap = rs->adts_cap ? rs->adts_cap : 8192;
        unsigned char *nd;
        while (ncap < rs->adts_len + (size_t)len) {
            if (ncap > SIZE_MAX / 2) { thread_mutex_unlock(&rs->lock); return; }
            ncap *= 2;
        }
        nd = realloc(rs->adts_acc, ncap);
        if (!nd) { thread_mutex_unlock(&rs->lock); return; }
        rs->adts_acc = nd;
        rs->adts_cap = ncap;
    }
    memcpy(rs->adts_acc + rs->adts_len, data, (size_t)len);
    rs->adts_len += (size_t)len;

    while (rs->adts_len - off >= 7) {
        const unsigned char *p = rs->adts_acc + off;
        size_t avail = rs->adts_len - off;
        unsigned int flen, hlen, raw_blocks, dur;

        if (p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) {
            off++;
            continue;
        }
        flen = ((unsigned int)(p[3] & 0x03) << 11) | ((unsigned int)p[4] << 3) | (p[5] >> 5);
        hlen = (p[1] & 0x01) ? 7u : 9u;
        raw_blocks = (p[6] & 0x03) + 1;
        if (flen < hlen || flen > 8191) {
            off++;
            continue;
        }
        if (avail < flen)
            break;
        dur = rs->aac_frame_samples * raw_blocks;
        rs_fmp4_add_locked(rs, p + hlen, (int)(flen - hlen), dur);
        off += flen;
    }
    if (off > 0) {
        if (off < rs->adts_len)
            memmove(rs->adts_acc, rs->adts_acc + off, rs->adts_len - off);
        rs->adts_len -= off;
    }
    thread_mutex_unlock(&rs->lock);
}

void remux_feed_mp3(struct remux_stream *rs, const unsigned char *frame, int len, uint32_t samples)
{
    if (rs == NULL || rs->codec != RM_CODEC_MP3 || rs->fm == NULL || frame == NULL || len <= 0 ||
        samples == 0)
        return;
    thread_mutex_lock(&rs->lock);
    rs_fmp4_add_locked(rs, frame, len, samples);
    thread_mutex_unlock(&rs->lock);
}

/* ------------------------------------------------------------------------- */
/* Destroy                                                                   */
/* ------------------------------------------------------------------------- */

void remux_destroy(void *p)
{
    struct remux_stream *rs = (struct remux_stream *)p;
    if (!rs)
        return;
    remux_clear_segments_locked(rs);
    rm_fmp4_free(rs->fm);
    rm_webm_free(rs->wm);
    free(rs->init);
    free(rs->wm_cur);
    free(rs->vp_prev);
    free(rs->adts_acc);
    thread_mutex_destroy(&rs->lock);
    free(rs);
}

/* ------------------------------------------------------------------------- */
/* HTTP request handling                                                     */
/* ------------------------------------------------------------------------- */

static int remux_path_leaf(const char *uri, char *mount, size_t mount_len,
                           char *leaf, size_t leaf_len)
{
    const char *end, *slash;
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

static int remux_parse_seg_number(const char *leaf, uint64_t *seq)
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

static int remux_parse_chunk_number(const char *leaf, uint64_t *seq)
{
    char *end = NULL;
    unsigned long long value;

    if (strncmp(leaf, "chunk-", 6) != 0)
        return -1;
    if (strlen(leaf) < 12 || strcmp(leaf + strlen(leaf) - 5, ".webm") != 0)
        return -1;
    value = strtoull(leaf + 6, &end, 10);
    if (!end || *end != '.')
        return -1;
    *seq = (uint64_t)value;
    return 0;
}

int format_remux_classic_enabled(source_t *source)
{
    struct remux_stream *rs;
    if (!source || !source->format || !source->format->remux)
        return 1;
    rs = (struct remux_stream *)source->format->remux;
    return (rs->protocols & REMUX_PROTOCOL_CLASSIC) != 0;
}

int format_remux_handle_request(client_t *client)
{
    char mount[512], leaf[128];
    const char *uri = client->uri;
    source_t *source = NULL;
    format_plugin_t *format = NULL;
    struct remux_stream *rs = NULL;
    unsigned char *copy = NULL;
    size_t copy_len = 0;
    char *text = NULL;
    size_t text_len = 0;
    const char *contenttype = NULL;
    const char *errmsg = NULL;
    int errstatus = 0;
    uint64_t seq = 0;
    int is_hls = 0, is_master = 0, is_dash = 0, is_init = 0, is_segment = 0;
    int is_fmp4_leaf = 0, is_webm_leaf = 0;
    int is_head = (client->parser && client->parser->req_type == httpp_req_head);
    unsigned int protocols;

    if (remux_path_leaf(uri, mount, sizeof(mount), leaf, sizeof(leaf)) < 0)
        return 0;
    if (!strcmp(leaf, "hls.m3u8") || !strcmp(leaf, "index.m3u8"))
        is_hls = 1;
    else if (!strcmp(leaf, "master.m3u8"))
        is_master = 1;
    else if (!strcmp(leaf, "manifest.mpd") || !strcmp(leaf, "dash.mpd"))
        is_dash = 1;
    else if (!strcmp(leaf, "init.mp4")) {
        is_init = 1;
        is_fmp4_leaf = 1;
    } else if (!strcmp(leaf, "init.webm")) {
        is_init = 1;
        is_webm_leaf = 1;
    } else if (remux_parse_seg_number(leaf, &seq) == 0) {
        is_segment = 1;
        is_fmp4_leaf = 1;
    } else if (remux_parse_chunk_number(leaf, &seq) == 0) {
        is_segment = 1;
        is_webm_leaf = 1;
    } else {
        return 0;
    }

    avl_tree_rlock(global.source_tree);
    source = source_find_mount_raw(mount);
    if (!source || !source->running || !source->format || !source->shutdown_rwlock) {
        avl_tree_unlock(global.source_tree);
        return 0;
    }
    thread_rwlock_rlock(source->shutdown_rwlock);
    format = source->format;
    if (!format || !format->remux) {
        thread_rwlock_unlock(source->shutdown_rwlock);
        avl_tree_unlock(global.source_tree);
        return 0;
    }
    rs = (struct remux_stream *)format->remux;
    protocols = rs->protocols;

    thread_mutex_lock(&rs->lock);

    if (is_hls) {
        if (!(protocols & REMUX_PROTOCOL_HLS)) {
            errstatus = 404; errmsg = "HLS is not enabled for this mount";
        } else if (!rs->have_init) {
            errstatus = 503; errmsg = "HLS stream is not ready";
        } else {
            text = remux_build_hls_locked(rs, &text_len);
            contenttype = "application/vnd.apple.mpegurl";
        }
    } else if (is_master) {
        if (!(protocols & REMUX_PROTOCOL_HLS)) {
            errstatus = 404; errmsg = "HLS is not enabled for this mount";
        } else if (!rs->have_init) {
            errstatus = 503; errmsg = "master playlist is not ready";
        } else {
            text = remux_build_master_locked(rs, &text_len);
            contenttype = "application/vnd.apple.mpegurl";
        }
    } else if (is_dash) {
        if (!(protocols & REMUX_PROTOCOL_DASH)) {
            errstatus = 404; errmsg = "DASH is not enabled for this mount";
        } else if (!rs->have_init) {
            errstatus = 503; errmsg = "DASH stream is not ready";
        } else {
            text = remux_build_dash_locked(rs, &text_len);
            contenttype = "application/dash+xml";
        }
    } else if (is_init) {
        if (!(protocols & (REMUX_PROTOCOL_HLS | REMUX_PROTOCOL_DASH))) {
            errstatus = 404; errmsg = "HLS/DASH are not enabled for this mount";
        } else if ((is_fmp4_leaf && rs_is_webm(rs)) || (is_webm_leaf && !rs_is_webm(rs))) {
            errstatus = 404; errmsg = "init segment not found";
        } else if (!rs->have_init || rs->init == NULL) {
            errstatus = 503; errmsg = "init segment is not ready";
        } else {
            copy = malloc(rs->init_len);
            if (copy) {
                memcpy(copy, rs->init, rs->init_len);
                copy_len = rs->init_len;
            }
            contenttype = rs_is_webm(rs) ? "audio/webm" : "audio/mp4";
        }
    } else if (is_segment) {
        rm_segment_t *seg;
        if (!(protocols & (REMUX_PROTOCOL_HLS | REMUX_PROTOCOL_DASH))) {
            errstatus = 404; errmsg = "HLS/DASH are not enabled for this mount";
        } else if ((is_fmp4_leaf && rs_is_webm(rs)) || (is_webm_leaf && !rs_is_webm(rs))) {
            errstatus = 404; errmsg = "segment not found";
        } else {
            for (seg = rs->seg_head; seg; seg = seg->next) {
                if (seg->seq == seq) {
                    copy = malloc(seg->len);
                    if (copy) {
                        memcpy(copy, seg->data, seg->len);
                        copy_len = seg->len;
                    }
                    break;
                }
            }
            contenttype = rs_is_webm(rs) ? "audio/webm" : "audio/iso.segment";
        }
    }
    thread_mutex_unlock(&rs->lock);

    thread_rwlock_unlock(source->shutdown_rwlock);
    avl_tree_unlock(global.source_tree);

    if (errstatus) {
        remux_send_error(client, errstatus, errmsg, is_head);
        return 1;
    }
    if (is_segment && !copy) {
        remux_send_error(client, 404, "segment not found", is_head);
        return 1;
    }
    if ((is_hls || is_master || is_dash) && !text) {
        remux_send_error(client, 500, "could not build manifest", is_head);
        return 1;
    }
    if (is_init && !copy) {
        remux_send_error(client, 500, "out of memory", is_head);
        return 1;
    }
    if (text) {
        remux_send_buffer(client, contenttype, (unsigned char *)text, text_len, is_head);
        free(text);
        return 1;
    }
    if (copy) {
        remux_send_buffer(client, contenttype, copy, copy_len, is_head);
        free(copy);
        return 1;
    }
    return 0;
}
