/* Icecast
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 *
 * format_webm_dash.c
 *
 * WebM DASH ingest (Vorbis in WebM as produced by BUTT's webm_mux) and
 * DASH manifest/segment presentation.
 *
 * Stream layout produced by the source:
 *
 *   EBML header + Segment (unknown size) + Info + Tracks   (init segment)
 *   (Cluster (unknown size) + Timecode + SimpleBlocks...)* (media chunks)
 *
 * Every Cluster is one DASH segment.  The formatter parses the EBML
 * element boundaries to split the stream into complete Clusters and
 * serves them as chunk-<N>.webm alongside an MPD with SegmentTimeline
 * (timescale 1000 ms).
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
#include "format_webm_dash.h"
#include "util.h"

#define CATMODULE "format-webm-dash"

#include "logging.h"

#define WEBM_MAX_INPUT_SIZE     (16U * 1024U * 1024U)
#define WEBM_SEGMENT_WINDOW     12
#define WEBM_DEFAULT_DURATION   2000ULL
#define WEBM_DEFAULT_BITRATE    128000U
#define WEBM_LISTENER_TTL       10
#define WEBM_LISTENER_KEY_LEN   160

#define WEBM_PROTOCOL_CLASSIC   0x01u
#define WEBM_PROTOCOL_HLS       0x02u
#define WEBM_PROTOCOL_DASH      0x04u

#define EBML_ID_CLUSTER  0x1F43B675u
#define EBML_ID_TIMECODE 0xE7u

typedef struct webm_listener_tag {
    struct webm_listener_tag *next;
    char key[WEBM_LISTENER_KEY_LEN];
    int has_media;
    time_t last_seen;
    time_t last_media;
} webm_listener_t;

typedef struct webm_segment_tag {
    struct webm_segment_tag *next;
    uint64_t seq;
    uint64_t start_ms;
    uint64_t duration_ms;
    unsigned char *data;
    size_t len;
} webm_segment_t;

typedef struct webm_dash_state_tag {
    mutex_t lock;

    /* Input bytes not yet consumed by the EBML parser. */
    unsigned char *input;
    size_t input_len;
    size_t input_cap;

    /* Init segment (EBML header + Segment header + Info + Tracks). */
    unsigned char *init;
    size_t init_len;
    int have_init;

    webm_segment_t *seg_head;
    webm_segment_t *seg_tail;
    unsigned int seg_count;
    uint64_t next_seq;

    unsigned int channels;
    unsigned int samplerate;
    unsigned int bitrate;
    char codec[32];
    char mount[512];
    time_t created_at;

    /* Active DASH listeners and stats publisher. */
    mutex_t listener_lock;
    webm_listener_t *listeners;
    int listener_running;
    int listener_thread_started;
    thread_type *listener_thread;
    unsigned int published_dash;

    /* Streaming protocol selection from Ice-Protocols. */
    unsigned int protocols;
    int protocols_seen;
} webm_dash_state_t;

static void webm_free_plugin(format_plugin_t *plugin);
static refbuf_t *webm_get_buffer(source_t *source);
static int webm_write_buf_to_client(client_t *client);
static void webm_write_buf_to_file(source_t *source, refbuf_t *refbuf);
static int webm_create_client_data(source_t *source, client_t *client);
static void webm_free_client_data(client_t *client);

static int webm_append(unsigned char **buf, size_t *len, size_t *cap,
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

/* ---- Minimal EBML reader ------------------------------------------------ */

/* Reads an EBML element ID (marker bits included).  Returns 1 on success,
 * 0 when more bytes are needed, -1 on error. */
static int ebml_read_id(const unsigned char *p, size_t len, uint32_t *id,
                        size_t *used)
{
    size_t n;
    size_t i;
    uint32_t v;

    if (len < 1)
        return 0;
    if (p[0] & 0x80)
        n = 1;
    else if (p[0] & 0x40)
        n = 2;
    else if (p[0] & 0x20)
        n = 3;
    else if (p[0] & 0x10)
        n = 4;
    else
        return -1;
    if (len < n)
        return 0;
    v = 0;
    for (i = 0; i < n; i++)
        v = (v << 8) | p[i];
    *id = v;
    *used = n;
    return 1;
}

/* Reads an EBML variable length size.  All-ones values are reported as
 * unknown size. */
static int ebml_read_size(const unsigned char *p, size_t len, uint64_t *size,
                          int *unknown, size_t *used)
{
    size_t n = 1;
    size_t i;
    unsigned char first;
    uint64_t mask = 0x80;
    uint64_t v;
    uint64_t all;

    if (len < 1)
        return 0;
    first = p[0];
    while (n <= 8 && !(first & mask)) {
        mask >>= 1;
        n++;
    }
    if (n > 8)
        return -1;
    if (len < n)
        return 0;
    v = first & (mask - 1);
    for (i = 1; i < n; i++)
        v = (v << 8) | p[i];
    if (n >= 8)
        all = 0x00FFFFFFFFFFFFFFULL;
    else
        all = ((uint64_t)1 << (7 * n)) - 1;
    if (v == all) {
        *unknown = 1;
        *size = 0;
    } else {
        *unknown = 0;
        *size = v;
    }
    *used = n;
    return 1;
}

static int ebml_elem_header(const unsigned char *p, size_t len, uint32_t *id,
                            uint64_t *size, int *unknown, size_t *hdr)
{
    int r1, r2;
    size_t u1 = 0, u2 = 0;

    r1 = ebml_read_id(p, len, id, &u1);
    if (r1 <= 0)
        return r1;
    r2 = ebml_read_size(p + u1, len - u1, size, unknown, &u2);
    if (r2 <= 0)
        return r2;
    *hdr = u1 + u2;
    return 1;
}

/* Scans the leading header elements until the first Cluster starts.
 * Returns 1 with *hdr_end set, 0 when more input is needed, -1 on error. */
static int webm_scan_header(const unsigned char *buf, size_t len,
                            size_t *hdr_end)
{
    size_t off = 0;
    int seen_ebml = 0;
    int seen_segment = 0;

    while (1) {
        uint32_t id;
        uint64_t size;
        int unknown;
        size_t hdr;
        int r;

        r = ebml_elem_header(buf + off, len - off, &id, &size, &unknown, &hdr);
        if (r <= 0)
            return r;
        if (id == EBML_ID_CLUSTER) {
            *hdr_end = off;
            return (seen_ebml && seen_segment) ? 1 : -1;
        }
        if (id == 0x1A45DFA3u) { /* EBML header */
            if (unknown)
                return -1;
            if (size > len - off - hdr)
                return 0;
            seen_ebml = 1;
            off += hdr + (size_t)size;
            continue;
        }
        if (id == 0x18538067u) { /* Segment (unknown size for live) */
            seen_segment = 1;
            off += hdr;
            continue;
        }
        if (unknown)
            return -1;
        if (size > len - off - hdr)
            return 0;
        off += hdr + (size_t)size;
    }
}

/* Finds the end of the Cluster starting at buf[0] by walking its child
 * elements until the next Cluster ID appears.  Returns 1 with *end set,
 * 0 when more input is needed, -1 on error. */
static int webm_find_cluster_end(const unsigned char *buf, size_t len,
                                 size_t *end)
{
    uint32_t id;
    uint64_t size;
    int unknown;
    size_t hdr;
    size_t off;
    int r;

    r = ebml_elem_header(buf, len, &id, &size, &unknown, &hdr);
    if (r <= 0)
        return r;
    if (id != EBML_ID_CLUSTER)
        return -1;
    off = hdr;

    while (1) {
        if (len - off >= 4 && buf[off] == 0x1F && buf[off + 1] == 0x43 &&
            buf[off + 2] == 0xB6 && buf[off + 3] == 0x75) {
            *end = off;
            return 1;
        }
        r = ebml_elem_header(buf + off, len - off, &id, &size, &unknown, &hdr);
        if (r < 0)
            return -1;
        if (r == 0)
            return 0;
        if (id == EBML_ID_CLUSTER) {
            *end = off;
            return 1;
        }
        if (unknown)
            return -1;
        if (size > len - off - hdr)
            return 0;
        off += hdr + (size_t)size;
    }
}

static uint64_t webm_cluster_timecode(const unsigned char *buf, size_t len)
{
    uint32_t id;
    uint64_t size;
    int unknown;
    size_t hdr;
    size_t off;
    int r;

    r = ebml_elem_header(buf, len, &id, &size, &unknown, &hdr);
    if (r <= 0 || id != EBML_ID_CLUSTER)
        return 0;
    off = hdr;

    while (off < len) {
        r = ebml_elem_header(buf + off, len - off, &id, &size, &unknown, &hdr);
        if (r <= 0 || unknown)
            break;
        if (off + hdr + (size_t)size > len)
            break;
        if (id == EBML_ID_TIMECODE) {
            uint64_t v = 0;
            size_t i;
            if (size > 8)
                break;
            for (i = 0; i < (size_t)size; i++)
                v = (v << 8) | buf[off + hdr + i];
            return v;
        }
        off += hdr + (size_t)size;
    }
    return 0;
}

/* ---- Segment ring ------------------------------------------------------- */

static void webm_clear_segments(webm_dash_state_t *state)
{
    while (state->seg_head) {
        webm_segment_t *seg = state->seg_head;
        state->seg_head = seg->next;
        free(seg->data);
        free(seg);
    }
    state->seg_tail = NULL;
    state->seg_count = 0;
}

static int webm_add_segment(webm_dash_state_t *state, const unsigned char *data,
                            size_t len, uint64_t start_ms)
{
    webm_segment_t *seg;
    uint64_t prev_duration;

    /* Finalize the duration of the previously open segment using the
       start time of the new cluster. */
    prev_duration = WEBM_DEFAULT_DURATION;
    if (state->seg_tail) {
        uint64_t diff = 0;
        if (start_ms > state->seg_tail->start_ms)
            diff = start_ms - state->seg_tail->start_ms;
        if (diff >= 100 && diff <= 30000) {
            state->seg_tail->duration_ms = diff;
            prev_duration = diff;
        } else if (state->seg_tail->duration_ms > 0) {
            prev_duration = state->seg_tail->duration_ms;
        }
    }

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
    seg->start_ms = start_ms;
    seg->duration_ms = prev_duration;

    if (state->seg_tail)
        state->seg_tail->next = seg;
    else
        state->seg_head = seg;
    state->seg_tail = seg;
    state->seg_count++;

    while (state->seg_count > WEBM_SEGMENT_WINDOW) {
        webm_segment_t *old = state->seg_head;
        state->seg_head = old->next;
        free(old->data);
        free(old);
        state->seg_count--;
    }
    return 0;
}

static refbuf_t *webm_refbuf_from_data(const unsigned char *data, size_t len,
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

/* Consume the next complete Cluster from the input buffer.
 * Returns 1 if a refbuf was produced, 0 if more input is needed, -1 on error. */
static int webm_parse_next(webm_dash_state_t *state, refbuf_t **out)
{
    *out = NULL;

    if (!state->have_init) {
        size_t hdr_end = 0;
        int r = webm_scan_header(state->input, state->input_len, &hdr_end);
        if (r < 0) {
            ICECAST_LOG_ERROR("Invalid WebM header in stream");
            return -1;
        }
        if (r == 0)
            return 0;
        state->init = malloc(hdr_end ? hdr_end : 1);
        if (!state->init)
            return -1;
        memcpy(state->init, state->input, hdr_end);
        state->init_len = hdr_end;
        /* WebM ingest may carry Vorbis or Opus (CodecID A_OPUS / OpusHead).
           Reflect the codec in the DASH manifest (codecs="opus"/"vorbis"). */
        {
            size_t i;
            int is_opus = 0;
            for (i = 0; i + 6 <= hdr_end; i++) {
                if (memcmp(state->init + i, "A_OPUS", 6) == 0) { is_opus = 1; break; }
            }
            if (!is_opus) {
                for (i = 0; i + 8 <= hdr_end; i++) {
                    if (memcmp(state->init + i, "OpusHead", 8) == 0) { is_opus = 1; break; }
                }
            }
            snprintf(state->codec, sizeof(state->codec), "%s", is_opus ? "opus" : "vorbis");
        }
        state->have_init = 1;
        memmove(state->input, state->input + hdr_end,
                state->input_len - hdr_end);
        state->input_len -= hdr_end;
        stats_event(state->mount, "mp4_ready", "1");
    }

    while (state->input_len < 4)
        return 0;

    if (!(state->input[0] == 0x1F && state->input[1] == 0x43 &&
          state->input[2] == 0xB6 && state->input[3] == 0x75)) {
        /* Resynchronise on the next Cluster ID. */
        size_t i;
        int found = 0;
        for (i = 1; i + 4 <= state->input_len; i++) {
            if (state->input[i] == 0x1F && state->input[i + 1] == 0x43 &&
                state->input[i + 2] == 0xB6 && state->input[i + 3] == 0x75) {
                memmove(state->input, state->input + i, state->input_len - i);
                state->input_len -= i;
                found = 1;
                break;
            }
        }
        if (!found)
            return 0;
    }

    {
        size_t clen = 0;
        uint64_t tc;
        int r = webm_find_cluster_end(state->input, state->input_len, &clen);
        if (r <= 0)
            return r;
        if (clen == 0)
            return -1;

        tc = webm_cluster_timecode(state->input, clen);
        if (webm_add_segment(state, state->input, clen, tc) < 0)
            return -1;
        *out = webm_refbuf_from_data(state->input, clen, 1);
        if (!*out)
            return -1;

        memmove(state->input, state->input + clen, state->input_len - clen);
        state->input_len -= clen;
        return 1;
    }
}

/* ---- Source request detection / plugin ---------------------------------- */

static int webm_token_eq(const char *s, size_t len, const char *lit)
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

int format_webm_dash_requested(source_t *source)
{
    const char *hdr;

    if (!source || !source->parser)
        return 0;
    hdr = httpp_getvar(source->parser, "ice-protocols");
    if (!hdr)
        return 0;
    while (*hdr) {
        const char *start;
        size_t len;

        while (*hdr == ',' || *hdr == ' ' || *hdr == '\t')
            hdr++;
        start = hdr;
        while (*hdr && *hdr != ',' && *hdr != ' ' && *hdr != '\t')
            hdr++;
        len = (size_t)(hdr - start);
        if (len && (webm_token_eq(start, len, "dash") ||
                    webm_token_eq(start, len, "hls")))
            return 1;
    }
    return 0;
}

static unsigned int webm_parse_protocols(const char *value)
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
        if (webm_token_eq(start, len, "classic"))
            bits |= WEBM_PROTOCOL_CLASSIC;
        else if (webm_token_eq(start, len, "hls"))
            bits |= WEBM_PROTOCOL_HLS;
        else if (webm_token_eq(start, len, "dash"))
            bits |= WEBM_PROTOCOL_DASH;
    }
    return bits;
}

static int webm_proto_enabled(const webm_dash_state_t *state, unsigned int bits)
{
    if (!state->protocols_seen)
        return 1;
    return (state->protocols & bits) != 0;
}

static unsigned int webm_ua_hash(const char *value)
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

static void webm_listener_prune_locked(webm_dash_state_t *state, time_t now)
{
    webm_listener_t **pp = &state->listeners;

    while (*pp) {
        webm_listener_t *entry = *pp;
        if (now - entry->last_seen > WEBM_LISTENER_TTL) {
            *pp = entry->next;
            free(entry);
        } else {
            pp = &entry->next;
        }
    }
}

static void webm_listener_publish(webm_dash_state_t *state, int expire)
{
    unsigned int dash = 0;
    time_t now = time(NULL);
    webm_listener_t *entry;

    thread_mutex_lock(&state->listener_lock);
    if (expire)
        webm_listener_prune_locked(state, now);
    for (entry = state->listeners; entry; entry = entry->next) {
        if (!entry->has_media || now - entry->last_media > WEBM_LISTENER_TTL)
            continue;
        dash++;
    }
    if (dash != state->published_dash) {
        state->published_dash = dash;
        thread_mutex_unlock(&state->listener_lock);
        stats_event_args(state->mount, "dash_listeners", "%u", dash);
        return;
    }
    thread_mutex_unlock(&state->listener_lock);
}

static void webm_listener_track(webm_dash_state_t *state, client_t *client,
                                int media)
{
    const char *ip = "-";
    const char *ua = NULL;
    char key[WEBM_LISTENER_KEY_LEN];
    time_t now = time(NULL);
    webm_listener_t *entry;

    if (client && client->con && client->con->ip)
        ip = client->con->ip;
    if (client && client->parser)
        ua = httpp_getvar(client->parser, "user-agent");
    snprintf(key, sizeof(key), "%s|%08x", ip, webm_ua_hash(ua));

    thread_mutex_lock(&state->listener_lock);
    for (entry = state->listeners; entry; entry = entry->next) {
        if (!strcmp(entry->key, key))
            break;
    }
    if (!entry) {
        webm_listener_prune_locked(state, now);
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
    if (media) {
        entry->has_media = 1;
        entry->last_media = now;
    }
    thread_mutex_unlock(&state->listener_lock);
    webm_listener_publish(state, 0);
}

static void *webm_listener_thread(void *arg)
{
    webm_dash_state_t *state = (webm_dash_state_t *)arg;

    while (1) {
        int running;

        thread_sleep(1000000);
        thread_mutex_lock(&state->listener_lock);
        running = state->listener_running;
        thread_mutex_unlock(&state->listener_lock);
        if (!running)
            break;
        webm_listener_publish(state, 1);
    }
    return NULL;
}

/* Parses "ice-bitrate=128;ice-channels=2;ice-samplerate=48000". */
static void webm_parse_audio_info(const char *value, unsigned int *samplerate,
                                  unsigned int *channels, unsigned int *bitrate)
{
    const char *p = value;

    while (p && *p) {
        const char *start;
        size_t len;
        char key[32];
        char val[32];
        const char *eq;
        size_t klen, vlen;

        while (*p == ';' || *p == ' ' || *p == '\t')
            p++;
        start = p;
        while (*p && *p != ';')
            p++;
        len = (size_t)(p - start);
        if (len == 0 || len >= 64)
            continue;
        eq = memchr(start, '=', len);
        if (!eq)
            continue;
        klen = (size_t)(eq - start);
        vlen = len - klen - 1;
        if (klen == 0 || klen >= sizeof(key) || vlen == 0 || vlen >= sizeof(val))
            continue;
        memcpy(key, start, klen);
        key[klen] = 0;
        memcpy(val, eq + 1, vlen);
        val[vlen] = 0;
        if (!strcmp(key, "ice-samplerate")) {
            long v = strtol(val, NULL, 10);
            if (v > 0)
                *samplerate = (unsigned int)v;
        } else if (!strcmp(key, "ice-channels")) {
            long v = strtol(val, NULL, 10);
            if (v > 0)
                *channels = (unsigned int)v;
        } else if (!strcmp(key, "ice-bitrate")) {
            long v = strtol(val, NULL, 10);
            if (v > 0)
                *bitrate = (unsigned int)v * 1000U;
        }
    }
}

static void webm_free_plugin(format_plugin_t *plugin)
{
    webm_dash_state_t *state = plugin->_state;

    if (state) {
        webm_listener_t *entry;
        if (state->listener_thread_started) {
            thread_mutex_lock(&state->listener_lock);
            state->listener_running = 0;
            thread_mutex_unlock(&state->listener_lock);
            thread_join(state->listener_thread);
            state->listener_thread_started = 0;
        }
        entry = state->listeners;
        while (entry) {
            webm_listener_t *next = entry->next;
            free(entry);
            entry = next;
        }
        state->listeners = NULL;
        thread_mutex_destroy(&state->listener_lock);
        webm_clear_segments(state);
        free(state->input);
        free(state->init);
        thread_mutex_destroy(&state->lock);
        free(state);
    }
    vorbis_comment_clear(&plugin->vc);
    free(plugin);
}

int format_webm_dash_get_plugin(source_t *source)
{
    webm_dash_state_t *state;
    format_plugin_t *plugin;
    const char *contenttype;
    const char *bitrate;
    const char *audioinfo;
    const char *protos;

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
    state->samplerate = 48000;
    state->channels = 2;
    state->bitrate = WEBM_DEFAULT_BITRATE;
    state->next_seq = 1;
    state->created_at = time(NULL);
    snprintf(state->codec, sizeof(state->codec), "vorbis");

    bitrate = httpp_getvar(source->parser, "ice-bitrate");
    if (bitrate) {
        long value = strtol(bitrate, NULL, 10);
        if (value > 0)
            state->bitrate = (unsigned int)value * 1000U;
    }
    audioinfo = httpp_getvar(source->parser, "ice-audio-info");
    if (audioinfo)
        webm_parse_audio_info(audioinfo, &state->samplerate, &state->channels,
                              &state->bitrate);

    state->protocols = WEBM_PROTOCOL_DASH;
    protos = httpp_getvar(source->parser, "ice-protocols");
    if (protos) {
        unsigned int bits = webm_parse_protocols(protos);
        state->protocols_seen = 1;
        if (bits)
            state->protocols = bits;
    }

    contenttype = httpp_getvar(source->parser, "content-type");
    if (!contenttype)
        contenttype = "audio/webm";

    plugin->type = FORMAT_TYPE_WEBM_DASH;
    plugin->get_buffer = webm_get_buffer;
    plugin->write_buf_to_client = webm_write_buf_to_client;
    plugin->write_buf_to_file = webm_write_buf_to_file;
    plugin->create_client_data = webm_create_client_data;
    plugin->free_plugin = webm_free_plugin;

    if (igloo_sp_replace(contenttype, &(plugin->contenttype), igloo_instance) !=
        igloo_ERROR_NONE) {
        ICECAST_LOG_ERROR("Cannot set content type for WebM DASH source %#H",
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

    {
        char proto_names[48];
        size_t pn = 0;
        proto_names[0] = 0;
        if (state->protocols & WEBM_PROTOCOL_CLASSIC) {
            pn += (size_t)snprintf(proto_names + pn, sizeof(proto_names) - pn, "%sclassic", pn ? "," : "");
        }
        if (state->protocols & WEBM_PROTOCOL_HLS) {
            pn += (size_t)snprintf(proto_names + pn, sizeof(proto_names) - pn, "%shls", pn ? "," : "");
        }
        if (state->protocols & WEBM_PROTOCOL_DASH) {
            pn += (size_t)snprintf(proto_names + pn, sizeof(proto_names) - pn, "%sdash", pn ? "," : "");
        }
        if (pn == 0) {
            snprintf(proto_names, sizeof(proto_names), "dash");
        }
        stats_event(state->mount, "mp4_protocols", proto_names);
    }
    stats_event(state->mount, "mp4_ready", "0");
    stats_event(state->mount, "hls_listeners", "0");
    stats_event(state->mount, "dash_listeners", "0");
    state->listener_running = 1;
    state->listener_thread = thread_create("WebM DASH Listener Stats",
                                           webm_listener_thread, state,
                                           THREAD_ATTACHED);
    state->listener_thread_started = 1;

    ICECAST_LOG_INFO("WebM DASH source initialized at %#H", source->mount);
    return 0;
}

int format_webm_dash_classic_enabled(source_t *source)
{
    webm_dash_state_t *state;

    if (!source || !source->format ||
        source->format->type != FORMAT_TYPE_WEBM_DASH)
        return 1;
    state = source->format->_state;
    if (!state || !state->protocols_seen)
        return 1;
    /* Vorbis WebM (HLS/DASH) and classic Ogg are mutually exclusive. */
    return (state->protocols & WEBM_PROTOCOL_CLASSIC) != 0;
}

static refbuf_t *webm_get_buffer(source_t *source)
{
    webm_dash_state_t *state = source->format->_state;
    refbuf_t *refbuf = NULL;
    unsigned char buf[16384];
    ssize_t bytes;
    int ret;

    while (1) {
        thread_mutex_lock(&state->lock);
        ret = webm_parse_next(state, &refbuf);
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
        if (state->input_len + (size_t)bytes > WEBM_MAX_INPUT_SIZE) {
            thread_mutex_unlock(&state->lock);
            ICECAST_LOG_ERROR("WebM cluster exceeds maximum size");
            source->running = 0;
            return NULL;
        }
        ret = webm_append(&state->input, &state->input_len, &state->input_cap,
                          buf, (size_t)bytes);
        thread_mutex_unlock(&state->lock);

        if (ret < 0) {
            source->running = 0;
            return NULL;
        }
    }
}

static int webm_write_buf_to_client(client_t *client)
{
    return format_generic_write_to_client(client);
}

static void webm_write_buf_to_file(source_t *source, refbuf_t *refbuf)
{
    source_write_dumpfile(source, refbuf->data, refbuf->len);
}

static int webm_create_client_data(source_t *source, client_t *client)
{
    webm_dash_state_t *state = source->format->_state;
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
    client->free_client_data = webm_free_client_data;
    thread_mutex_unlock(&state->lock);
    return 0;
}

static void webm_free_client_data(client_t *client)
{
    free(client->format_data);
    client->format_data = NULL;
}

/* ---- Manifest and HTTP -------------------------------------------------- */

static int webm_appendf(char **buf, size_t *len, size_t cap, const char *fmt,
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

static void webm_iso8601(time_t value, char *buf, size_t len)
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

static char *webm_build_hls(webm_dash_state_t *state, size_t *out_len)
{
    const size_t cap = 4096 + WEBM_SEGMENT_WINDOW * 128;
    char *body = malloc(cap);
    size_t len = 0;
    webm_segment_t *seg;
    unsigned int target = 2;
    uint64_t max_dur = 0;

    if (!body)
        return NULL;

    for (seg = state->seg_head; seg; seg = seg->next) {
        uint64_t dur = seg->duration_ms ? seg->duration_ms : WEBM_DEFAULT_DURATION;
        if (dur > max_dur)
            max_dur = dur;
    }
    if (max_dur > 0)
        target = (unsigned int)((max_dur + 999) / 1000);
    if (target < 1)
        target = 1;

    if (webm_appendf(&body, &len, cap, "#EXTM3U\n") < 0 ||
        webm_appendf(&body, &len, cap, "#EXT-X-VERSION:7\n") < 0 ||
        webm_appendf(&body, &len, cap, "#EXT-X-TARGETDURATION:%u\n", target) < 0 ||
        webm_appendf(&body, &len, cap, "#EXT-X-MEDIA-SEQUENCE:%llu\n",
                     (unsigned long long)(state->seg_head ? state->seg_head->seq
                                                          : state->next_seq)) < 0 ||
        webm_appendf(&body, &len, cap, "#EXT-X-MAP:URI=\"init.webm\"\n") < 0 ||
        webm_appendf(&body, &len, cap, "#EXT-X-INDEPENDENT-SEGMENTS\n") < 0) {
        free(body);
        return NULL;
    }

    for (seg = state->seg_head; seg; seg = seg->next) {
        uint64_t dur = seg->duration_ms ? seg->duration_ms : WEBM_DEFAULT_DURATION;
        if (webm_appendf(&body, &len, cap, "#EXTINF:%.3f,\n", (double)dur / 1000.0) < 0 ||
            webm_appendf(&body, &len, cap, "chunk-%llu.webm\n",
                         (unsigned long long)seg->seq) < 0) {
            free(body);
            return NULL;
        }
    }

    *out_len = len;
    return body;
}

static char *webm_build_dash(webm_dash_state_t *state, size_t *out_len)
{
    const size_t cap = 8192 + WEBM_SEGMENT_WINDOW * 192;
    char *body = malloc(cap);
    size_t len = 0;
    char available[64];
    char published[64];
    webm_segment_t *seg;
    unsigned int channels = state->channels ? state->channels : 2;
    unsigned int samplerate = state->samplerate ? state->samplerate : 48000;

    if (!body)
        return NULL;

    webm_iso8601(state->created_at, available, sizeof(available));
    webm_iso8601(time(NULL), published, sizeof(published));

    if (webm_appendf(&body, &len, cap,
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                     "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" "
                     "profiles=\"urn:mpeg:dash:profile:isoff-live:2011\" "
                     "type=\"dynamic\" minimumUpdatePeriod=\"PT2S\" "
                     "availabilityStartTime=\"%s\" publishTime=\"%s\" "
                     "timeShiftBufferDepth=\"PT30S\" suggestedPresentationDelay=\"PT6S\" "
                     "minBufferTime=\"PT2S\">\n"
                     "<Period id=\"p0\" start=\"PT0S\">\n"
                     "<AdaptationSet id=\"0\" contentType=\"audio\" "
                     "mimeType=\"audio/webm\" startWithSAP=\"1\" "
                     "segmentAlignment=\"true\" subsegmentAlignment=\"true\" "
                     "subsegmentStartsWithSAP=\"1\" bitstreamSwitching=\"true\">\n"
                     "<Representation id=\"audio\" mimeType=\"audio/webm\" "
                     "codecs=\"%s\" bandwidth=\"%u\" audioSamplingRate=\"%u\">\n"
                     "<AudioChannelConfiguration schemeIdUri=\"urn:mpeg:dash:23003:3:"
                     "audio_channel_configuration:2011\" value=\"%u\"/>\n"
                     "<SegmentTemplate timescale=\"1000\" initialization=\"init.webm\" "
                     "media=\"chunk-$Number$.webm\" startNumber=\"%llu\">\n"
                     "<SegmentTimeline>\n",
                     available, published, state->codec, state->bitrate,
                     samplerate, channels,
                     (unsigned long long)(state->seg_head ? state->seg_head->seq
                                                          : state->next_seq)) < 0) {
        free(body);
        return NULL;
    }

    for (seg = state->seg_head; seg; seg = seg->next) {
        if (webm_appendf(&body, &len, cap, "<S t=\"%llu\" d=\"%llu\" r=\"0\"/>\n",
                         (unsigned long long)seg->start_ms,
                         (unsigned long long)(seg->duration_ms ?
                                              seg->duration_ms :
                                              WEBM_DEFAULT_DURATION)) < 0) {
            free(body);
            return NULL;
        }
    }

    if (webm_appendf(&body, &len, cap,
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

static int webm_send_buffer(client_t *client, const char *contenttype,
                            const unsigned char *body, size_t body_len)
{
    refbuf_t *refbuf;
    size_t cap;
    ssize_t header_len;
    int extra;

    if (body_len > UINT32_MAX - 4096)
        return -1;

    cap = (size_t)body_len + 4096;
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

static int webm_send_error(client_t *client, int status, const char *message)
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

static int webm_path_leaf(const char *uri, char *mount, size_t mount_len,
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

static int webm_parse_chunk_number(const char *leaf, uint64_t *seq)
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

int format_webm_dash_handle_request(client_t *client)
{
    char mount[512];
    char leaf[128];
    const char *uri = client->uri;
    source_t *source = NULL;
    format_plugin_t *format = NULL;
    webm_dash_state_t *state = NULL;
    unsigned char *copy = NULL;
    size_t copy_len = 0;
    char *text = NULL;
    size_t text_len = 0;
    const char *contenttype = NULL;
    const char *errmsg = NULL;
    int errstatus = 0;
    uint64_t seq = 0;
    int is_hls = 0;
    int is_dash = 0;
    int is_init = 0;
    int is_segment = 0;

    if (webm_path_leaf(uri, mount, sizeof(mount), leaf, sizeof(leaf)) < 0)
        return 0;

    if (!strcmp(leaf, "hls.m3u8") || !strcmp(leaf, "index.m3u8")) {
        is_hls = 1;
    } else if (!strcmp(leaf, "manifest.mpd") || !strcmp(leaf, "dash.mpd")) {
        is_dash = 1;
    } else if (!strcmp(leaf, "init.webm")) {
        is_init = 1;
    } else if (webm_parse_chunk_number(leaf, &seq) == 0) {
        is_segment = 1;
    } else {
        return 0;
    }

    avl_tree_rlock(global.source_tree);
    source = source_find_mount_raw(mount);
    if (!source || !source->running || !source->format ||
        source->format->type != FORMAT_TYPE_WEBM_DASH ||
        !source->shutdown_rwlock) {
        avl_tree_unlock(global.source_tree);
        return 0;
    }

    thread_rwlock_rlock(source->shutdown_rwlock);
    format = source->format;
    if (!format || format->type != FORMAT_TYPE_WEBM_DASH || !format->_state) {
        thread_rwlock_unlock(source->shutdown_rwlock);
        avl_tree_unlock(global.source_tree);
        return 0;
    }
    state = format->_state;

    thread_mutex_lock(&state->lock);

    if (is_hls) {
        if (!webm_proto_enabled(state, WEBM_PROTOCOL_HLS)) {
            errstatus = 404;
            errmsg = "HLS is not enabled for this mount";
        } else if (!state->have_init || !state->seg_head) {
            errstatus = 503;
            errmsg = "HLS stream is not ready";
        } else {
            text = webm_build_hls(state, &text_len);
            contenttype = "application/vnd.apple.mpegurl";
        }
    } else if (is_dash) {
        if (!webm_proto_enabled(state, WEBM_PROTOCOL_DASH)) {
            errstatus = 404;
            errmsg = "DASH is not enabled for this mount";
        } else if (!state->have_init) {
            errstatus = 503;
            errmsg = "DASH stream is not ready";
        } else {
            text = webm_build_dash(state, &text_len);
            contenttype = "application/dash+xml";
        }
    } else if (is_init) {
        if (!webm_proto_enabled(state, WEBM_PROTOCOL_HLS | WEBM_PROTOCOL_DASH)) {
            errstatus = 404;
            errmsg = "HLS/DASH are not enabled for this mount";
        } else if (!state->have_init) {
            errstatus = 503;
            errmsg = "init segment is not ready";
        } else {
            copy = malloc(state->init_len);
            if (copy) {
                memcpy(copy, state->init, state->init_len);
                copy_len = state->init_len;
            }
            contenttype = "audio/webm";
        }
    } else if (is_segment) {
        if (!webm_proto_enabled(state, WEBM_PROTOCOL_HLS | WEBM_PROTOCOL_DASH)) {
            errstatus = 404;
            errmsg = "HLS/DASH are not enabled for this mount";
        } else {
            webm_segment_t *seg;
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
            contenttype = "audio/webm";
        }
    }

    thread_mutex_unlock(&state->lock);

    if (!errstatus && ((is_hls || is_dash) ? (text != NULL) : (copy != NULL)))
        webm_listener_track(state, client, (is_init || is_segment) ? 1 : 0);

    thread_rwlock_unlock(source->shutdown_rwlock);
    avl_tree_unlock(global.source_tree);

    if (errstatus) {
        webm_send_error(client, errstatus, errmsg);
        return 1;
    }
    if (is_segment && !copy) {
        webm_send_error(client, 404, "segment not found");
        return 1;
    }
    if ((is_hls || is_dash) && !text) {
        webm_send_error(client, 500, "could not build manifest");
        return 1;
    }
    if ((is_init || is_segment) && !copy) {
        webm_send_error(client, 500, "out of memory");
        return 1;
    }

    if (text) {
        webm_send_buffer(client, contenttype, (unsigned char *)text, text_len);
        free(text);
        return 1;
    }
    if (copy) {
        webm_send_buffer(client, contenttype, copy, copy_len);
        free(copy);
        return 1;
    }
    return 0;
}
