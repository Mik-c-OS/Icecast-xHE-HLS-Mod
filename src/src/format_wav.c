/* Icecast
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 *
 * format_wav.c
 *
 * Uncompressed WAV (RIFF/PCM/IEEE float) live source handler.
 *
 * The source (BUTT) sends one RIFF/fmt/data header with unknown sizes
 * (0xFFFFFFFF) followed by raw sample blocks.  This handler parses the
 * source header once, strips it from the broadcast queue and emits
 * block-aligned PCM payload buffers marked as sync points.  Every client
 * receives its own fresh 44-byte RIFF header with unknown sizes prepended
 * to the HTTP response, so late joiners always start at a valid block
 * boundary with a valid WAV header.
 *
 * Experimental HLS/DASH output: when the source requests HLS and/or DASH
 * (Ice-Protocols) and the payload is uncompressed PCM/float (WAVE format
 * tag 1 or 3, 16/24/32 bit integer or 32 bit float), the block-aligned PCM
 * is additionally packed into fragmented MP4 (ISO/IEC 23003-5 ipcm/fpcm
 * sample entry with pcmC and, for stereo, chnl) and published as
 * init.mp4 / seg-N.m4s with the same URL layout as the other fMP4 codecs.
 * The classic progressive WAV stream is not affected by this path.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>

#include <igloo/sp.h>
#include <igloo/error.h>

#include "common/thread/thread.h"

#include "global.h"
#include "refbuf.h"
#include "source.h"
#include "client.h"
#include "connection.h"
#include "fserve.h"
#include "util.h"
#include "common/thread/thread.h"
#include "common/avl/avl.h"
#include "stats.h"
#include "format.h"
#include "common/httpp/httpp.h"
#include "logging.h"

#include "format_wav.h"

#define CATMODULE "format-wav"

#define WAV_READ_CHUNK  16384
#define WAV_MAX_HEADER  65536
#define WAV_MAX_ACC     (WAV_MAX_HEADER + WAV_READ_CHUNK + 64)
#define WAV_HDR_SIZE    44

typedef struct {
    mutex_t lock;

    /* Accumulated unconsumed source bytes.  After the header has been
       consumed this only holds PCM payload (less than block_align plus
       whatever the last read returned). */
    unsigned char *acc;
    size_t acc_len;
    size_t acc_cap;

    int header_ready;
    int have_fmt;
    uint16_t format_tag;
    uint16_t sub_format;
    uint16_t channels;
    uint16_t block_align;
    uint16_t bits_per_sample;
    uint32_t sample_rate;
    uint32_t byte_rate;
    unsigned char fmt_raw[256];
    uint16_t fmt_size;

    /* Hints from ice-audio-info before the RIFF header is parsed. */
    unsigned int hint_samplerate;
    unsigned int hint_channels;

    /* Experimental fMP4 HLS/DASH output built from the PCM payload. */
    int protocols;
    int protocols_seen;
    void *fmp4;
} wav_state_t;

#define WAV_PROTOCOL_CLASSIC  0x01u
#define WAV_PROTOCOL_HLS      0x02u
#define WAV_PROTOCOL_DASH     0x04u
#define WAV_SEGMENT_WINDOW    12
#define WAV_FMP4_SAMPLE_FRAMES 1024

/* ---- Classic WAV helpers ------------------------------------------------- */

static uint16_t wav_rd16(const unsigned char *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t wav_rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wav_wr16(unsigned char *p, uint16_t v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
}

static void wav_wr32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static int wav_need_fact(uint16_t tag)
{
    return tag != 1 && tag != 3;
}

static size_t wav_header_total(uint16_t fmt_size, int have_fact)
{
    return 12 + 8 + (size_t)fmt_size + (have_fact ? 12 : 0) + 8;
}

static size_t wav_build_header_ex(unsigned char *hdr, size_t hdr_cap,
                                  const unsigned char *fmt_raw, uint16_t fmt_size,
                                  uint16_t format_tag, uint16_t channels,
                                  uint32_t sample_rate, uint32_t byte_rate,
                                  uint16_t block_align, uint16_t bits_per_sample,
                                  uint32_t data_len, int streaming,
                                  uint32_t fact_samples)
{
    size_t need = wav_header_total(fmt_size, wav_need_fact(format_tag));
    size_t p = 0;
    uint32_t riff_size;

    if (fmt_raw == NULL || fmt_size < 16 || hdr_cap < need)
        return 0;
    if (block_align == 0)
        block_align = (uint16_t)(channels * ((bits_per_sample + 7) / 8));
    if (byte_rate == 0)
        byte_rate = sample_rate * (uint32_t)block_align;
    if (streaming)
        riff_size = 0xFFFFFFFFU;
    else
        riff_size = (uint32_t)(need - 8 + data_len);

    memcpy(hdr + p, "RIFF", 4); p += 4;
    wav_wr32(hdr + p, riff_size); p += 4;
    memcpy(hdr + p, "WAVE", 4); p += 4;
    memcpy(hdr + p, "fmt ", 4); p += 4;
    wav_wr32(hdr + p, fmt_size); p += 4;
    memcpy(hdr + p, fmt_raw, fmt_size); p += fmt_size;
    if (wav_need_fact(format_tag)) {
        memcpy(hdr + p, "fact", 4); p += 4;
        wav_wr32(hdr + p, 4); p += 4;
        wav_wr32(hdr + p, streaming ? 0xFFFFFFFFU : fact_samples); p += 4;
    }
    memcpy(hdr + p, "data", 4); p += 4;
    wav_wr32(hdr + p, streaming ? 0xFFFFFFFFU : data_len); p += 4;
    (void)channels; (void)sample_rate; (void)byte_rate; (void)block_align; (void)bits_per_sample;
    return p;
}

static void wav_build_header(const wav_state_t *s, unsigned char *hdr, size_t hdr_cap, size_t *out_len)
{
    unsigned char fallback[16];
    const unsigned char *fmt = s->fmt_raw;
    uint16_t fmt_size = s->fmt_size;

    if (fmt_size < 16) {
        memset(fallback, 0, sizeof(fallback));
        wav_wr16(fallback + 0, s->format_tag);
        wav_wr16(fallback + 2, s->channels);
        wav_wr32(fallback + 4, s->sample_rate);
        wav_wr32(fallback + 8, s->byte_rate);
        wav_wr16(fallback + 12, s->block_align);
        wav_wr16(fallback + 14, s->bits_per_sample);
        fmt = fallback;
        fmt_size = 16;
    }
    *out_len = wav_build_header_ex(hdr, hdr_cap, fmt, fmt_size, s->format_tag,
                                   s->channels, s->sample_rate, s->byte_rate,
                                   s->block_align, s->bits_per_sample, 0, 1, 0);
}

/* Inspect state->acc for a complete RIFF header up to and including the
 * "data" chunk header.  Returns 1 when complete (header bytes are consumed
 * from acc and parameters stored), 0 if more data is needed, -1 on error. */
static int wav_try_parse_header(wav_state_t *s)
{
    const unsigned char *acc = s->acc;
    size_t len = s->acc_len;
    size_t p = 12;

    if (len < 12)
        return 0;
    if (memcmp(acc, "RIFF", 4) != 0 || memcmp(acc + 8, "WAVE", 4) != 0)
        return -1;

    while (1) {
        uint32_t size;
        size_t total;

        if (p + 8 > len)
            return 0;
        size = wav_rd32(acc + p + 4);

        if (memcmp(acc + p, "data", 4) == 0) {
            size_t header_len;

            if (!s->have_fmt)
                return -1;
            header_len = p + 8;
            if (header_len > len)
                return 0;
            if (header_len < len)
                memmove(s->acc, s->acc + header_len, len - header_len);
            s->acc_len = len - header_len;
            s->header_ready = 1;
            return 1;
        }

        if (size > 0x40000000U)
            return -1;

        if (memcmp(acc + p, "fmt ", 4) == 0) {
            if (size < 16)
                return -1;
            total = 8 + (size_t)size + (size & 1U);
            if (p + total > len)
                return 0;
            s->format_tag = wav_rd16(acc + p + 8);
            s->channels = wav_rd16(acc + p + 10);
            s->sample_rate = wav_rd32(acc + p + 12);
            s->byte_rate = wav_rd32(acc + p + 16);
            s->block_align = wav_rd16(acc + p + 20);
            s->bits_per_sample = wav_rd16(acc + p + 22);
            s->sub_format = 0;
            if (size > sizeof(s->fmt_raw))
                return -1;
            memcpy(s->fmt_raw, acc + p + 8, size);
            s->fmt_size = (uint16_t)size;
            if (s->format_tag == 0xFFFE) {
                if (size < 40)
                    return -1;
                s->sub_format = wav_rd16(acc + p + 8 + 24);
            }
            if (s->channels == 0 || s->channels > 8 ||
                s->sample_rate == 0 || s->sample_rate > 384000 ||
                s->bits_per_sample > 64)
                return -1;
            if (s->bits_per_sample == 0 && s->format_tag != 0x0031 &&
                s->format_tag != 0x0002 && s->format_tag != 0x0011)
                return -1;
            if (s->block_align == 0 || s->block_align > 8192) {
                if (s->bits_per_sample > 0 && s->bits_per_sample <= 64)
                    s->block_align = (uint16_t)(s->channels *
                                      ((s->bits_per_sample + 7) / 8));
            }
            if (s->block_align == 0 || s->block_align > 8192)
                return -1;
            s->have_fmt = 1;
            p += total;
            continue;
        }

        /* Unknown chunk: skip it. */
        total = 8 + (size_t)size + (size & 1U);
        if (p + total > len)
            return 0;
        p += total;
    }
}

/* Parses "ice-bitrate=128;ice-channels=2;ice-samplerate=48000". */
static void wav_parse_audio_info(const char *value, wav_state_t *state)
{
    const char *p = value;

    while (p && *p) {
        const char *end = strchr(p, ';');
        char key[64];
        char val[64];
        size_t n;

        if (!end)
            end = p + strlen(p);
        n = (size_t)(end - p);
        if (n > 0 && n < 128) {
            char tmp[128];
            char *eq;
            memcpy(tmp, p, n);
            tmp[n] = '\0';
            eq = strchr(tmp, '=');
            if (eq) {
                *eq = '\0';
                snprintf(key, sizeof(key), "%s", tmp);
                snprintf(val, sizeof(val), "%s", eq + 1);
                if (!strcmp(key, "ice-samplerate")) {
                    long v = strtol(val, NULL, 10);
                    if (v > 0)
                        state->hint_samplerate = (unsigned int)v;
                } else if (!strcmp(key, "ice-channels")) {
                    long v = strtol(val, NULL, 10);
                    if (v > 0)
                        state->hint_channels = (unsigned int)v;
                }
            }
        }
        p = *end ? end + 1 : end;
    }
}

static int wav_acc_append(wav_state_t *s, const unsigned char *data, size_t len)
{
    if (s->acc_len + len > WAV_MAX_ACC)
        return -1;
    if (s->acc_len + len > s->acc_cap) {
        size_t cap = s->acc_cap ? s->acc_cap : 4096;
        unsigned char *n;
        while (cap < s->acc_len + len)
            cap *= 2;
        if (cap > WAV_MAX_ACC)
            cap = WAV_MAX_ACC;
        n = realloc(s->acc, cap);
        if (!n)
            return -1;
        s->acc = n;
        s->acc_cap = cap;
    }
    memcpy(s->acc + s->acc_len, data, len);
    s->acc_len += len;
    return 0;
}

/* ---- PCM fMP4 remuxer / segmenter (ISO/IEC 23003-5 ipcm/fpcm) ------------- */

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
    int err;
} wav_mbuf_t;

typedef struct {
    uint32_t dur;
    uint32_t size;
    uint32_t flags;
} wav_fmp4_sample_t;

typedef struct wav_fmp4_segment_tag {
    struct wav_fmp4_segment_tag *next;
    uint64_t seq;
    uint64_t tfdt;
    uint64_t duration_ts;
    double duration;
    int discontinuity;
    unsigned char *data;
    size_t len;
} wav_fmp4_segment_t;

typedef struct {
    mutex_t lock;
    int ready;
    int is_float;               /* 1 = fpcm, 0 = ipcm */
    int big_endian;             /* 1: mdat big-endian (pcmC format_flags = 0),
                                   0: mdat little-endian (format_flags = 1) */
    unsigned int channels;
    unsigned int bits;          /* 16, 24 or 32 */
    unsigned int block_align;   /* bytes per PCM frame (all channels) */
    uint32_t samplerate;
    uint32_t bitrate;
    char codec[8];              /* "ipcm" or "fpcm" */

    unsigned char *init;
    size_t init_len;

    /* Fragment under construction (one fragment per ~1 second). */
    wav_fmp4_sample_t *samples;
    int nsamples;
    int cap_samples;
    unsigned char *frag;
    size_t frag_len;
    size_t frag_cap;
    uint32_t frag_dur;          /* in samplerate ticks */
    unsigned char *scratch;     /* reusable byte-swap buffer */
    size_t scratch_cap;
    uint64_t next_bt;
    uint32_t mfhd_seq;

    /* Published fragments (ring). */
    wav_fmp4_segment_t *seg_head;
    wav_fmp4_segment_t *seg_tail;
    unsigned int seg_count;
    uint64_t next_seg_seq;
    uint64_t next_tfdt;

    /* Discontinuity / DASH period state (one period per init epoch). */
    unsigned int period_index;
    uint64_t epoch_duration_ts;         /* finished epochs, samplerate ticks */
    uint64_t current_epoch_duration_ts; /* current epoch, samplerate ticks */
    unsigned int discontinuity_seq;
    int pending_discontinuity;
    time_t created_at;
} wav_fmp4_state_t;

static int wav_mb_reserve(wav_mbuf_t *b, size_t extra)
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
    ncap = b->cap ? b->cap : 2048;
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

static void wav_mb_put(wav_mbuf_t *b, const void *src, size_t n)
{
    if (n == 0 || b->err)
        return;
    if (wav_mb_reserve(b, n) != 0)
        return;
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void wav_mb_u8(wav_mbuf_t *b, unsigned v)
{
    unsigned char c = (unsigned char)v;
    wav_mb_put(b, &c, 1);
}

static void wav_mb_u16(wav_mbuf_t *b, uint16_t v)
{
    unsigned char c[2];
    c[0] = (unsigned char)(v >> 8);
    c[1] = (unsigned char)v;
    wav_mb_put(b, c, 2);
}

static void wav_mb_u32(wav_mbuf_t *b, uint32_t v)
{
    unsigned char c[4];
    c[0] = (unsigned char)(v >> 24);
    c[1] = (unsigned char)(v >> 16);
    c[2] = (unsigned char)(v >> 8);
    c[3] = (unsigned char)v;
    wav_mb_put(b, c, 4);
}

static void wav_mb_u64(wav_mbuf_t *b, uint64_t v)
{
    wav_mb_u32(b, (uint32_t)(v >> 32));
    wav_mb_u32(b, (uint32_t)v);
}

static void wav_mb_zeros(wav_mbuf_t *b, int n)
{
    static const unsigned char z[32] = {0};
    while (n > 0) {
        int c = n > 32 ? 32 : n;
        wav_mb_put(b, z, (size_t)c);
        n -= c;
    }
}

static size_t wav_mb_box_begin(wav_mbuf_t *b, const char *type)
{
    size_t off = b->len;
    wav_mb_u32(b, 0);
    wav_mb_put(b, type, 4);
    return off;
}

static void wav_mb_box_end(wav_mbuf_t *b, size_t off)
{
    uint32_t sz;
    unsigned char *p;
    if (b->err || b->len < off + 4)
        return;
    sz = (uint32_t)(b->len - off);
    p = b->data + off;
    p[0] = (unsigned char)(sz >> 24);
    p[1] = (unsigned char)(sz >> 16);
    p[2] = (unsigned char)(sz >> 8);
    p[3] = (unsigned char)sz;
}

static void wav_mb_matrix(wav_mbuf_t *b)
{
    wav_mb_u32(b, 0x00010000); wav_mb_u32(b, 0); wav_mb_u32(b, 0);
    wav_mb_u32(b, 0); wav_mb_u32(b, 0x00010000); wav_mb_u32(b, 0);
    wav_mb_u32(b, 0); wav_mb_u32(b, 0); wav_mb_u32(b, 0x40000000);
}

/* Builds ftyp + moov with an ipcm/fpcm sample entry, chnl (for >1 channel)
 * and pcmC (format_flags + bit depth).  The layout matches BUTT's fMP4
 * recorder and FFmpeg's mov muxer. */
static int wav_fmp4_build_init_locked(wav_fmp4_state_t *f)
{
    wav_mbuf_t b = {0};
    size_t b_ftyp, b_moov, b_mvhd, b_trak, b_tkhd, b_mdia, b_mdhd, b_hdlr;
    size_t b_minf, b_smhd, b_dinf, b_dref, b_url, b_stbl, b_stsd;
    size_t b_entry, b_stts, b_stsc, b_stsz, b_stco, b_mvex, b_trex;
    uint32_t sr = f->samplerate;
    unsigned int channels = f->channels;
    const char *entry_type = f->is_float ? "fpcm" : "ipcm";

    if (sr == 0 || channels < 1)
        return -1;

    b_ftyp = wav_mb_box_begin(&b, "ftyp");
    wav_mb_put(&b, "iso6", 4);
    wav_mb_u32(&b, 0);
    wav_mb_put(&b, "iso6", 4);
    wav_mb_put(&b, "isom", 4);
    wav_mb_put(&b, "cmfc", 4);
    wav_mb_put(&b, "mp41", 4);
    wav_mb_put(&b, "mp42", 4);
    wav_mb_put(&b, "dash", 4);
    wav_mb_box_end(&b, b_ftyp);

    b_moov = wav_mb_box_begin(&b, "moov");

    b_mvhd = wav_mb_box_begin(&b, "mvhd");
    wav_mb_u32(&b, 0);
    wav_mb_u32(&b, 0); wav_mb_u32(&b, 0);
    wav_mb_u32(&b, sr);
    wav_mb_u32(&b, 0);
    wav_mb_u32(&b, 0x00010000);
    wav_mb_u16(&b, 0x0100);
    wav_mb_zeros(&b, 10);
    wav_mb_matrix(&b);
    wav_mb_zeros(&b, 24);
    wav_mb_u32(&b, 2);
    wav_mb_box_end(&b, b_mvhd);

    b_trak = wav_mb_box_begin(&b, "trak");
    b_tkhd = wav_mb_box_begin(&b, "tkhd");
    wav_mb_u32(&b, 0x00000007);
    wav_mb_u32(&b, 0); wav_mb_u32(&b, 0);
    wav_mb_u32(&b, 1);
    wav_mb_u32(&b, 0);
    wav_mb_u32(&b, 0);
    wav_mb_zeros(&b, 8);
    wav_mb_u16(&b, 0); wav_mb_u16(&b, 0);
    wav_mb_u16(&b, 0x0100); wav_mb_u16(&b, 0);
    wav_mb_matrix(&b);
    wav_mb_u32(&b, 0); wav_mb_u32(&b, 0);
    wav_mb_box_end(&b, b_tkhd);

    b_mdia = wav_mb_box_begin(&b, "mdia");
    b_mdhd = wav_mb_box_begin(&b, "mdhd");
    wav_mb_u32(&b, 0);
    wav_mb_u32(&b, 0); wav_mb_u32(&b, 0);
    wav_mb_u32(&b, sr);
    wav_mb_u32(&b, 0);
    wav_mb_u16(&b, 0x55c4); wav_mb_u16(&b, 0);
    wav_mb_box_end(&b, b_mdhd);

    b_hdlr = wav_mb_box_begin(&b, "hdlr");
    wav_mb_u32(&b, 0);
    wav_mb_u32(&b, 0);
    wav_mb_put(&b, "soun", 4);
    wav_mb_zeros(&b, 12);
    wav_mb_u8(&b, 0);
    wav_mb_box_end(&b, b_hdlr);

    b_minf = wav_mb_box_begin(&b, "minf");
    b_smhd = wav_mb_box_begin(&b, "smhd");
    wav_mb_u32(&b, 0); wav_mb_u16(&b, 0); wav_mb_u16(&b, 0);
    wav_mb_box_end(&b, b_smhd);

    b_dinf = wav_mb_box_begin(&b, "dinf");
    b_dref = wav_mb_box_begin(&b, "dref");
    wav_mb_u32(&b, 0); wav_mb_u32(&b, 1);
    b_url = wav_mb_box_begin(&b, "url ");
    wav_mb_u32(&b, 1);
    wav_mb_box_end(&b, b_url);
    wav_mb_box_end(&b, b_dref);
    wav_mb_box_end(&b, b_dinf);

    b_stbl = wav_mb_box_begin(&b, "stbl");
    b_stsd = wav_mb_box_begin(&b, "stsd");
    wav_mb_u32(&b, 0); wav_mb_u32(&b, 1);
    b_entry = wav_mb_box_begin(&b, entry_type);
    wav_mb_zeros(&b, 6);
    wav_mb_u16(&b, 1);                 /* data_reference_index */
    wav_mb_zeros(&b, 8);
    wav_mb_u16(&b, (uint16_t)channels);
    wav_mb_u16(&b, 16);                /* base samplesize (pcmC carries real size) */
    wav_mb_u16(&b, 0);
    wav_mb_u16(&b, 0);
    wav_mb_u32(&b, sr << 16);
    if (channels > 1) {
        size_t b_chnl = wav_mb_box_begin(&b, "chnl");
        wav_mb_u32(&b, 0);
        wav_mb_u8(&b, 1);              /* stream_structure */
        wav_mb_u8(&b, channels == 2 ? 2 : 0);
        if (channels == 2)
            wav_mb_zeros(&b, 8);
        wav_mb_box_end(&b, b_chnl);
    }
    {
        size_t b_pcmc = wav_mb_box_begin(&b, "pcmC");
        wav_mb_u32(&b, 0);
        wav_mb_u8(&b, f->big_endian ? 0 : 1); /* format_flags: bit0 = little endian */
        wav_mb_u8(&b, (unsigned char)f->bits);
        wav_mb_box_end(&b, b_pcmc);
    }
    wav_mb_box_end(&b, b_entry);
    wav_mb_box_end(&b, b_stsd);

    b_stts = wav_mb_box_begin(&b, "stts"); wav_mb_u32(&b, 0); wav_mb_u32(&b, 0); wav_mb_box_end(&b, b_stts);
    b_stsc = wav_mb_box_begin(&b, "stsc"); wav_mb_u32(&b, 0); wav_mb_u32(&b, 0); wav_mb_box_end(&b, b_stsc);
    b_stsz = wav_mb_box_begin(&b, "stsz"); wav_mb_u32(&b, 0); wav_mb_u32(&b, 0); wav_mb_u32(&b, 0); wav_mb_box_end(&b, b_stsz);
    b_stco = wav_mb_box_begin(&b, "stco"); wav_mb_u32(&b, 0); wav_mb_u32(&b, 0); wav_mb_box_end(&b, b_stco);
    wav_mb_box_end(&b, b_stbl);
    wav_mb_box_end(&b, b_minf);
    wav_mb_box_end(&b, b_mdia);
    wav_mb_box_end(&b, b_trak);

    b_mvex = wav_mb_box_begin(&b, "mvex");
    b_trex = wav_mb_box_begin(&b, "trex");
    wav_mb_u32(&b, 0); wav_mb_u32(&b, 1); wav_mb_u32(&b, 1);
    wav_mb_u32(&b, WAV_FMP4_SAMPLE_FRAMES); wav_mb_u32(&b, 0); wav_mb_u32(&b, 0);
    wav_mb_box_end(&b, b_trex);
    wav_mb_box_end(&b, b_mvex);

    wav_mb_box_end(&b, b_moov);
    if (b.err || b.data == NULL) {
        free(b.data);
        return -1;
    }
    free(f->init);
    f->init = b.data;
    f->init_len = b.len;
    return 0;
}

static void wav_fmp4_clear_segments_locked(wav_fmp4_state_t *f)
{
    while (f->seg_head) {
        wav_fmp4_segment_t *seg = f->seg_head;
        f->seg_head = seg->next;
        free(seg->data);
        free(seg);
    }
    f->seg_tail = NULL;
    f->seg_count = 0;
}

static void wav_fmp4_reset_fragment_locked(wav_fmp4_state_t *f)
{
    f->nsamples = 0;
    f->frag_len = 0;
    f->frag_dur = 0;
    f->next_bt = 0;
    f->next_tfdt = 0;
    f->mfhd_seq = 1;
}

/* Completes the current fragment (moof + mdat) and appends it to the ring. */
static int wav_fmp4_flush_locked(wav_fmp4_state_t *f)
{
    wav_mbuf_t moof = {0};
    size_t box, mfhd, traf, tfhd, tfdt, trun, data_off_pos;
    uint32_t data_offset;
    wav_fmp4_segment_t *seg;
    unsigned char *out;
    size_t out_len;
    int i;

    if (f->nsamples <= 0)
        return 0;

    box = wav_mb_box_begin(&moof, "moof");
    mfhd = wav_mb_box_begin(&moof, "mfhd");
    wav_mb_u32(&moof, 0);
    wav_mb_u32(&moof, f->mfhd_seq++);
    wav_mb_box_end(&moof, mfhd);

    traf = wav_mb_box_begin(&moof, "traf");
    tfhd = wav_mb_box_begin(&moof, "tfhd");
    wav_mb_u32(&moof, 0x00020000);      /* default-base-is-moof */
    wav_mb_u32(&moof, 1);               /* track_ID */
    wav_mb_box_end(&moof, tfhd);

    tfdt = wav_mb_box_begin(&moof, "tfdt");
    wav_mb_u32(&moof, 0x01000000);      /* version 1 */
    wav_mb_u64(&moof, f->next_bt);
    wav_mb_box_end(&moof, tfdt);

    trun = wav_mb_box_begin(&moof, "trun");
    wav_mb_u32(&moof, 0x00000701);      /* data-offset, duration, size, flags */
    wav_mb_u32(&moof, (uint32_t)f->nsamples);
    data_off_pos = moof.len;
    wav_mb_u32(&moof, 0);
    for (i = 0; i < f->nsamples; i++) {
        wav_mb_u32(&moof, f->samples[i].dur);
        wav_mb_u32(&moof, f->samples[i].size);
        wav_mb_u32(&moof, f->samples[i].flags);
    }
    wav_mb_box_end(&moof, trun);
    wav_mb_box_end(&moof, traf);
    wav_mb_box_end(&moof, box);

    if (moof.err || moof.data == NULL) {
        free(moof.data);
        return -1;
    }
    data_offset = (uint32_t)moof.len + 8;
    moof.data[data_off_pos + 0] = (unsigned char)(data_offset >> 24);
    moof.data[data_off_pos + 1] = (unsigned char)(data_offset >> 16);
    moof.data[data_off_pos + 2] = (unsigned char)(data_offset >> 8);
    moof.data[data_off_pos + 3] = (unsigned char)data_offset;

    out_len = moof.len + 8 + f->frag_len;
    out = malloc(out_len);
    if (out == NULL) {
        free(moof.data);
        return -1;
    }
    memcpy(out, moof.data, moof.len);
    out[moof.len + 0] = (unsigned char)((8 + f->frag_len) >> 24);
    out[moof.len + 1] = (unsigned char)((8 + f->frag_len) >> 16);
    out[moof.len + 2] = (unsigned char)((8 + f->frag_len) >> 8);
    out[moof.len + 3] = (unsigned char)(8 + f->frag_len);
    memcpy(out + moof.len + 4, "mdat", 4);
    memcpy(out + moof.len + 8, f->frag, f->frag_len);
    free(moof.data);

    seg = calloc(1, sizeof(*seg));
    if (seg == NULL) {
        free(out);
        return -1;
    }
    seg->data = out;
    seg->len = out_len;
    seg->seq = f->next_seg_seq++;
    seg->tfdt = f->next_bt;
    seg->duration_ts = f->frag_dur;
    seg->duration = (double)f->frag_dur / (double)f->samplerate;
    seg->discontinuity = f->pending_discontinuity;
    f->pending_discontinuity = 0;

    if (f->seg_tail)
        f->seg_tail->next = seg;
    else
        f->seg_head = seg;
    f->seg_tail = seg;
    f->seg_count++;
    while (f->seg_count > WAV_SEGMENT_WINDOW) {
        wav_fmp4_segment_t *old = f->seg_head;
        f->seg_head = old->next;
        free(old->data);
        free(old);
        f->seg_count--;
    }

    f->current_epoch_duration_ts += f->frag_dur;
    f->next_tfdt = f->next_bt + f->frag_dur;
    f->next_bt += f->frag_dur;
    f->frag_len = 0;
    f->nsamples = 0;
    f->frag_dur = 0;
    return 0;
}

/* Copies one PCM block into the fragment buffer, converting little-endian
 * WAV samples to big-endian when requested (in place into the fragment
 * buffer, no per-sample allocation and no extra scratch buffer needed). */
static int wav_fmp4_add_sample_locked(wav_fmp4_state_t *f,
                                      const unsigned char *data, size_t bytes,
                                      uint32_t frames)
{
    if (frames == 0 || bytes == 0)
        return 0;
    /* Cut a fragment after about one second, matching BUTT's fMP4 muxer. */
    if (f->nsamples > 0 && (uint64_t)f->frag_dur + frames > f->samplerate) {
        if (wav_fmp4_flush_locked(f) != 0)
            return -1;
    }
    if (f->nsamples >= f->cap_samples) {
        int ncap = f->cap_samples > 0 ? f->cap_samples * 2 : 64;
        wav_fmp4_sample_t *ns = realloc(f->samples, (size_t)ncap * sizeof(*ns));
        if (ns == NULL)
            return -1;
        f->samples = ns;
        f->cap_samples = ncap;
    }
    if (f->frag_len + bytes > f->frag_cap) {
        size_t ncap = f->frag_cap > 0 ? f->frag_cap : 16384;
        unsigned char *nf;
        while (ncap < f->frag_len + bytes) {
            if (ncap > SIZE_MAX / 2)
                return -1;
            ncap *= 2;
        }
        nf = realloc(f->frag, ncap);
        if (nf == NULL)
            return -1;
        f->frag = nf;
        f->frag_cap = ncap;
    }
    if (f->big_endian && f->bits > 8) {
        size_t unit = (size_t)f->bits / 8;
        size_t i;
        unsigned char *dst = f->frag + f->frag_len;
        const unsigned char *src = data;
        for (i = 0; i + unit <= bytes; i += unit) {
            size_t j;
            for (j = 0; j < unit; j++)
                dst[i + j] = src[i + unit - 1 - j];
        }
        if (i < bytes)
            memcpy(dst + i, src + i, bytes - i);
    }
    else {
        memcpy(f->frag + f->frag_len, data, bytes);
    }
    f->frag_len += bytes;
    f->samples[f->nsamples].dur = frames;
    f->samples[f->nsamples].size = (uint32_t)bytes;
    f->samples[f->nsamples].flags = 0x02000000u; /* sync sample */
    f->nsamples++;
    f->frag_dur += frames;
    return 0;
}

static void wav_fmp4_feed_locked(wav_fmp4_state_t *f, const unsigned char *data, size_t len)
{
    size_t off = 0;
    size_t frame_bytes;

    if (!f->ready || data == NULL || len == 0)
        return;
    frame_bytes = f->block_align;
    if (frame_bytes == 0)
        return;
    while (off + frame_bytes <= len) {
        size_t frames = (len - off) / frame_bytes;
        size_t bytes;
        if (frames > WAV_FMP4_SAMPLE_FRAMES)
            frames = WAV_FMP4_SAMPLE_FRAMES;
        bytes = frames * frame_bytes;
        if (wav_fmp4_add_sample_locked(f, data + off, bytes, (uint32_t)frames) != 0)
            break;
        off += bytes;
    }
}

static void wav_fmp4_destroy(wav_fmp4_state_t *f)
{
    if (!f)
        return;
    wav_fmp4_clear_segments_locked(f);
    free(f->init);
    free(f->samples);
    free(f->frag);
    free(f->scratch);
    thread_mutex_destroy(&f->lock);
    free(f);
}

/* Starts a new init epoch on the same source connection (new RIFF header /
 * reconnect): the current fragment is completed, the old epoch's duration is
 * accumulated for the DASH Period start and the segment ring is replaced,
 * mirroring format_mp4.c's new-moov handling. */
static int wav_fmp4_begin_epoch_locked(wav_fmp4_state_t *f)
{
    wav_fmp4_flush_locked(f);
    f->epoch_duration_ts += f->current_epoch_duration_ts;
    f->current_epoch_duration_ts = 0;
    wav_fmp4_clear_segments_locked(f);
    wav_fmp4_reset_fragment_locked(f);
    f->discontinuity_seq++;
    f->period_index++;
    f->pending_discontinuity = 1;
    return 0;
}

static int wav_fmp4_parse_endianness_le(const char *v)
{
    if (v == NULL)
        return 0;
    while (*v == ' ' || *v == '\t')
        v++;
    return (tolower((unsigned char)v[0]) == 'l');
}

static void wav_publish_protocols(source_t *source, unsigned int protocols)
{
    char proto_names[48];
    size_t pn = 0;

    if (!source)
        return;
    proto_names[0] = 0;
    if (protocols & WAV_PROTOCOL_CLASSIC) {
        pn += (size_t)snprintf(proto_names + pn, sizeof(proto_names) - pn, "%sclassic", pn ? "," : "");
    }
    if (protocols & WAV_PROTOCOL_HLS) {
        pn += (size_t)snprintf(proto_names + pn, sizeof(proto_names) - pn, "%shls", pn ? "," : "");
    }
    if (protocols & WAV_PROTOCOL_DASH) {
        pn += (size_t)snprintf(proto_names + pn, sizeof(proto_names) - pn, "%sdash", pn ? "," : "");
    }
    if (pn == 0) {
        snprintf(proto_names, sizeof(proto_names), "classic");
    }
    stats_event(source->mount, "mp4_protocols", proto_names);
    stats_event(source->mount, "mp4_ready", "1");
    stats_event(source->mount, "hls_listeners", "0");
    stats_event(source->mount, "dash_listeners", "0");
}

/* Called from the source thread whenever a (new) RIFF header was parsed. */
static void wav_fmp4_configure(wav_state_t *ws, source_t *source)
{
    wav_fmp4_state_t *f;
    unsigned int tag, bits, channels, block_align;
    int is_float, valid, first_epoch;
    const char *e;

    if (!(ws->protocols & (WAV_PROTOCOL_HLS | WAV_PROTOCOL_DASH)))
        return;

    tag = ws->format_tag == 0xFFFE ? ws->sub_format : ws->format_tag;
    bits = ws->bits_per_sample;
    channels = ws->channels;
    block_align = channels * ((bits + 7) / 8);
    is_float = (tag == 3);
    valid = (ws->sample_rate > 0 && channels >= 1 && channels <= 8 &&
             ((tag == 1 && (bits == 16 || bits == 24 || bits == 32)) ||
              (tag == 3 && bits == 32)) &&
             ws->block_align == block_align);

    if (!valid) {
        thread_mutex_lock(&ws->lock);
        ws->protocols &= ~(WAV_PROTOCOL_HLS | WAV_PROTOCOL_DASH);
        if (!(ws->protocols & WAV_PROTOCOL_CLASSIC))
            ws->protocols |= WAV_PROTOCOL_CLASSIC;
        {
            int protocols = ws->protocols;
            thread_mutex_unlock(&ws->lock);
            ICECAST_LOG_WARN("WAV source %#H: PCM fMP4 HLS/DASH requires PCM 16/24/32 bit or float32 (tag %u, %u bit, block_align %u); classic only",
                             source->mount, tag, bits, ws->block_align);
            wav_publish_protocols(source, (unsigned int)protocols);
        }
        return;
    }

    thread_mutex_lock(&ws->lock);
    f = (wav_fmp4_state_t *)ws->fmp4;
    if (f == NULL) {
        f = calloc(1, sizeof(*f));
        if (f != NULL) {
            thread_mutex_create(&f->lock);
            f->next_seg_seq = 1;
            f->mfhd_seq = 1;
            f->created_at = time(NULL);
            ws->fmp4 = f;
        }
    }
    thread_mutex_unlock(&ws->lock);
    if (f == NULL) {
        thread_mutex_lock(&ws->lock);
        ws->protocols &= ~(WAV_PROTOCOL_HLS | WAV_PROTOCOL_DASH);
        if (!(ws->protocols & WAV_PROTOCOL_CLASSIC))
            ws->protocols |= WAV_PROTOCOL_CLASSIC;
        {
            int protocols = ws->protocols;
            thread_mutex_unlock(&ws->lock);
            wav_publish_protocols(source, (unsigned int)protocols);
        }
        return;
    }

    e = httpp_getvar(source->parser, "x-butt-pcm-endianness");

    thread_mutex_lock(&f->lock);
    first_epoch = !f->ready;
    if (!first_epoch)
        wav_fmp4_begin_epoch_locked(f);
    f->is_float = is_float;
    f->big_endian = wav_fmp4_parse_endianness_le(e) ? 0 : 1;
    f->channels = channels;
    f->bits = bits;
    f->block_align = block_align;
    f->samplerate = ws->sample_rate;
    f->bitrate = ws->sample_rate * block_align * 8u;
    snprintf(f->codec, sizeof(f->codec), "%s", is_float ? "fpcm" : "ipcm");
    if (f->init != NULL) {
        free(f->init);
        f->init = NULL;
        f->init_len = 0;
    }
    if (wav_fmp4_build_init_locked(f) != 0) {
        f->ready = 0;
        thread_mutex_unlock(&f->lock);
        ICECAST_LOG_ERROR("WAV source %#H: could not build PCM fMP4 init segment", source->mount);
        thread_mutex_lock(&ws->lock);
        ws->protocols &= ~(WAV_PROTOCOL_HLS | WAV_PROTOCOL_DASH);
        if (!(ws->protocols & WAV_PROTOCOL_CLASSIC))
            ws->protocols |= WAV_PROTOCOL_CLASSIC;
        {
            int protocols = ws->protocols;
            thread_mutex_unlock(&ws->lock);
            wav_publish_protocols(source, (unsigned int)protocols);
        }
        return;
    }
    f->ready = 1;
    thread_mutex_unlock(&f->lock);

    ICECAST_LOG_INFO("WAV source %#H: fMP4 PCM remuxer ready (%s, %u Hz, %u ch, %u bit, %s-endian, %s)",
                     source->mount, f->codec, f->samplerate, f->channels, f->bits,
                     f->big_endian ? "big" : "little",
                     first_epoch ? "first init" : "discontinuity / new init");
}

static void wav_fmp4_feed(wav_state_t *ws, const unsigned char *data, size_t len)
{
    wav_fmp4_state_t *f;

    if (!ws || !data || !len)
        return;
    thread_mutex_lock(&ws->lock);
    f = (wav_fmp4_state_t *)ws->fmp4;
    thread_mutex_unlock(&ws->lock);
    if (!f)
        return;
    thread_mutex_lock(&f->lock);
    wav_fmp4_feed_locked(f, data, len);
    thread_mutex_unlock(&f->lock);
}

/* ---- fMP4 HLS/DASH presentation of the PCM remuxer ------------------------ */

static int wav_appendf(char **buf, size_t *len, size_t cap, const char *fmt, ...)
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

static void wav_iso8601(time_t value, char *buf, size_t len)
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

static char *wav_fmp4_build_hls_locked(wav_fmp4_state_t *f, size_t *out_len)
{
    const size_t cap = 8192 + WAV_SEGMENT_WINDOW * 160;
    char *body = malloc(cap);
    size_t len = 0;
    unsigned int target = 2;
    wav_fmp4_segment_t *seg;
    double max_dur = 0.0;

    if (!body)
        return NULL;
    for (seg = f->seg_head; seg; seg = seg->next) {
        if (seg->duration > max_dur)
            max_dur = seg->duration;
    }
    if (max_dur > 0.0)
        target = (unsigned int)(max_dur + 0.999);
    if (target < 1)
        target = 1;

    if (wav_appendf(&body, &len, cap, "#EXTM3U\n") < 0 ||
        wav_appendf(&body, &len, cap, "#EXT-X-VERSION:7\n") < 0 ||
        wav_appendf(&body, &len, cap, "#EXT-X-TARGETDURATION:%u\n", target) < 0 ||
        wav_appendf(&body, &len, cap, "#EXT-X-MEDIA-SEQUENCE:%llu\n",
                    (unsigned long long)(f->seg_head ? f->seg_head->seq : f->next_seg_seq)) < 0) {
        free(body);
        return NULL;
    }
    if (f->discontinuity_seq > 1) {
        if (wav_appendf(&body, &len, cap, "#EXT-X-DISCONTINUITY-SEQUENCE:%u\n",
                        f->discontinuity_seq - 1) < 0) {
            free(body);
            return NULL;
        }
    }
    if (wav_appendf(&body, &len, cap, "#EXT-X-INDEPENDENT-SEGMENTS\n") < 0 ||
        wav_appendf(&body, &len, cap, "#EXT-X-MAP:URI=\"init.mp4\"\n") < 0) {
        free(body);
        return NULL;
    }
    for (seg = f->seg_head; seg; seg = seg->next) {
        if (seg->discontinuity &&
            wav_appendf(&body, &len, cap, "#EXT-X-DISCONTINUITY\n") < 0) {
            free(body);
            return NULL;
        }
        if (wav_appendf(&body, &len, cap, "#EXTINF:%.3f,\n", seg->duration) < 0 ||
            wav_appendf(&body, &len, cap, "seg-%llu.m4s\n",
                        (unsigned long long)seg->seq) < 0) {
            free(body);
            return NULL;
        }
    }
    *out_len = len;
    return body;
}

static char *wav_fmp4_build_master_locked(wav_fmp4_state_t *f, size_t *out_len)
{
    const size_t cap = 1024;
    char *body = malloc(cap);
    size_t len = 0;

    if (!body)
        return NULL;
    if (wav_appendf(&body, &len, cap,
                    "#EXTM3U\n"
                    "#EXT-X-VERSION:7\n"
                    "#EXT-X-INDEPENDENT-SEGMENTS\n"
                    "#EXT-X-STREAM-INF:BANDWIDTH=%u,CODECS=\"%s\"\n"
                    "hls.m3u8\n",
                    f->bitrate, f->codec) < 0) {
        free(body);
        return NULL;
    }
    *out_len = len;
    return body;
}

static char *wav_fmp4_build_dash_locked(wav_fmp4_state_t *f, size_t *out_len)
{
    const size_t cap = 8192 + WAV_SEGMENT_WINDOW * 192;
    char *body = malloc(cap);
    size_t len = 0;
    char available[64];
    char published[64];
    wav_fmp4_segment_t *seg;
    uint32_t timescale = f->samplerate ? f->samplerate : 48000;
    unsigned int channels = f->channels ? f->channels : 2;
    unsigned long long start_ms =
        (unsigned long long)((f->epoch_duration_ts * 1000ULL) / (uint64_t)timescale);

    if (!body)
        return NULL;
    wav_iso8601(f->created_at, available, sizeof(available));
    wav_iso8601(time(NULL), published, sizeof(published));

    if (wav_appendf(&body, &len, cap,
                    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" "
                    "profiles=\"urn:mpeg:dash:profile:isoff-live:2011\" "
                    "type=\"dynamic\" minimumUpdatePeriod=\"PT2S\" "
                    "availabilityStartTime=\"%s\" publishTime=\"%s\" "
                    "timeShiftBufferDepth=\"PT30S\" suggestedPresentationDelay=\"PT6S\" "
                    "minBufferTime=\"PT2S\">\n"
                    "<Period id=\"p%u\" start=\"PT%llu.%03lluS\">\n"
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
                    available, published, f->period_index,
                    start_ms / 1000ULL, start_ms % 1000ULL,
                    f->codec, f->samplerate, f->bitrate, f->codec, f->samplerate,
                    channels, timescale,
                    (unsigned long long)(f->seg_head ? f->seg_head->seq : f->next_seg_seq)) < 0) {
        free(body);
        return NULL;
    }
    for (seg = f->seg_head; seg; seg = seg->next) {
        if (wav_appendf(&body, &len, cap, "<S t=\"%llu\" d=\"%llu\" r=\"0\"/>\n",
                        (unsigned long long)seg->tfdt,
                        (unsigned long long)seg->duration_ts) < 0) {
            free(body);
            return NULL;
        }
    }
    if (wav_appendf(&body, &len, cap,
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

static int wav_send_buffer(client_t *client, const char *contenttype,
                           const unsigned char *body, size_t body_len,
                           int head_only)
{
    refbuf_t *refbuf;
    size_t cap;
    ssize_t header_len;
    int extra;
    char range_line[96];
    size_t start = 0, send_len = body_len, body_off = 0;
    int partial = 0;
    int status = 200;
    const char *range = httpp_getvar(client->parser, "range");

    range_line[0] = 0;
    if (range && body_len > 0) {
        /* Single "bytes=first-last" / "bytes=start-" / "bytes=-suffix" range. */
        const char *p = range;
        while (*p == ' ' || *p == '\t') p++;
        if ((p[0] == 'b' || p[0] == 'B') && (p[1] == 'y' || p[1] == 'Y') &&
            (p[2] == 't' || p[2] == 'T') && (p[3] == 'e' || p[3] == 'E') &&
            (p[4] == 's' || p[4] == 'S') && p[5] == '=') {
            unsigned long long first = 0, last = 0;
            int has_first = 0, has_last = 0;
            p += 6;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '-') {
                p++;
                while (isdigit((unsigned char)*p)) {
                    last = last * 10 + (unsigned long long)(*p - '0');
                    if (last > (unsigned long long)body_len)
                        last = (unsigned long long)body_len;
                    has_last = 1;
                    p++;
                }
                if (has_last && last > 0) {
                    start = (last >= body_len) ? 0 : (size_t)(body_len - last);
                    send_len = body_len - start;
                    partial = 1;
                }
            }
            else {
                while (isdigit((unsigned char)*p)) {
                    first = first * 10 + (unsigned long long)(*p - '0');
                    if (first > (unsigned long long)body_len)
                        first = (unsigned long long)body_len + 1;
                    has_first = 1;
                    p++;
                }
                if (has_first && *p == '-') {
                    p++;
                    if (isdigit((unsigned char)*p)) {
                        while (isdigit((unsigned char)*p)) {
                            last = last * 10 + (unsigned long long)(*p - '0');
                            if (last > (unsigned long long)body_len)
                                last = (unsigned long long)body_len;
                            has_last = 1;
                            p++;
                        }
                    }
                    if (first < body_len && (!has_last || last >= first)) {
                        start = (size_t)first;
                        send_len = has_last ? (size_t)(last - first + 1) : body_len - start;
                        partial = 1;
                    }
                }
            }
            if (partial) {
                status = 206;
                body_off = start;
                snprintf(range_line, sizeof(range_line),
                         "Content-Range: bytes %zu-%zu/%zu\r\n",
                         start, start + send_len - 1, body_len);
            }
        }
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
    return fserve_add_client(client, NULL);
}

static int wav_send_error(client_t *client, int status, const char *message, int head_only)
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

static int wav_path_leaf(const char *uri, char *mount, size_t mount_len,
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

static int wav_parse_seg_number(const char *leaf, uint64_t *seq)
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

int format_wav_classic_enabled(source_t *source)
{
    wav_state_t *state;
    int protocols;

    if (!source || !source->format || source->format->type != FORMAT_TYPE_WAV ||
        !source->format->_state)
        return 1;
    state = (wav_state_t *)source->format->_state;
    thread_mutex_lock(&state->lock);
    protocols = state->protocols;
    if (!state->protocols_seen) {
        thread_mutex_unlock(&state->lock);
        return 1;
    }
    thread_mutex_unlock(&state->lock);
    return (protocols & WAV_PROTOCOL_CLASSIC) != 0;
}

int format_wav_handle_request(client_t *client)
{
    char mount[512];
    char leaf[128];
    const char *uri = client->uri;
    source_t *source = NULL;
    format_plugin_t *format = NULL;
    wav_state_t *ws = NULL;
    wav_fmp4_state_t *f = NULL;
    unsigned char *copy = NULL;
    unsigned char *init_copy = NULL;
    size_t copy_len = 0, init_copy_len = 0;
    char *text = NULL;
    size_t text_len = 0;
    const char *contenttype = NULL;
    const char *errmsg = NULL;
    int errstatus = 0;
    uint64_t seq = 0;
    int protocols = 0;
    int is_hls = 0, is_master = 0, is_dash = 0, is_init = 0, is_segment = 0;
    int is_head = (client->parser->req_type == httpp_req_head);

    if (wav_path_leaf(uri, mount, sizeof(mount), leaf, sizeof(leaf)) < 0)
        return 0;

    if (!strcmp(leaf, "hls.m3u8") || !strcmp(leaf, "index.m3u8"))
        is_hls = 1;
    else if (!strcmp(leaf, "master.m3u8"))
        is_master = 1;
    else if (!strcmp(leaf, "manifest.mpd") || !strcmp(leaf, "dash.mpd"))
        is_dash = 1;
    else if (!strcmp(leaf, "init.mp4"))
        is_init = 1;
    else if (wav_parse_seg_number(leaf, &seq) == 0)
        is_segment = 1;
    else
        return 0;

    avl_tree_rlock(global.source_tree);
    source = source_find_mount_raw(mount);
    if (!source || !source->running || !source->format ||
        source->format->type != FORMAT_TYPE_WAV || !source->shutdown_rwlock) {
        avl_tree_unlock(global.source_tree);
        return 0;
    }

    thread_rwlock_rlock(source->shutdown_rwlock);
    format = source->format;
    if (!format || format->type != FORMAT_TYPE_WAV || !format->_state) {
        thread_rwlock_unlock(source->shutdown_rwlock);
        avl_tree_unlock(global.source_tree);
        return 0;
    }
    ws = (wav_state_t *)format->_state;
    thread_mutex_lock(&ws->lock);
    protocols = ws->protocols;
    f = (wav_fmp4_state_t *)ws->fmp4;
    thread_mutex_unlock(&ws->lock);

    if (f != NULL) {
        thread_mutex_lock(&f->lock);
        if (is_hls) {
            if (!(protocols & WAV_PROTOCOL_HLS)) {
                errstatus = 404;
                errmsg = "HLS is not enabled for this mount";
            } else if (!f->ready) {
                errstatus = 503;
                errmsg = "HLS stream is not ready";
            } else {
                text = wav_fmp4_build_hls_locked(f, &text_len);
                contenttype = "application/vnd.apple.mpegurl";
            }
        } else if (is_master) {
            if (!(protocols & WAV_PROTOCOL_HLS)) {
                errstatus = 404;
                errmsg = "HLS is not enabled for this mount";
            } else if (!f->ready) {
                errstatus = 503;
                errmsg = "master playlist is not ready";
            } else {
                text = wav_fmp4_build_master_locked(f, &text_len);
                contenttype = "application/vnd.apple.mpegurl";
            }
        } else if (is_dash) {
            if (!(protocols & WAV_PROTOCOL_DASH)) {
                errstatus = 404;
                errmsg = "DASH is not enabled for this mount";
            } else if (!f->ready) {
                errstatus = 503;
                errmsg = "DASH stream is not ready";
            } else {
                text = wav_fmp4_build_dash_locked(f, &text_len);
                contenttype = "application/dash+xml";
            }
        } else if (is_init) {
            if (!(protocols & (WAV_PROTOCOL_HLS | WAV_PROTOCOL_DASH))) {
                errstatus = 404;
                errmsg = "HLS/DASH are not enabled for this mount";
            } else if (!f->ready || f->init == NULL) {
                errstatus = 503;
                errmsg = "init segment is not ready";
            } else {
                init_copy = malloc(f->init_len);
                if (init_copy) {
                    memcpy(init_copy, f->init, f->init_len);
                    init_copy_len = f->init_len;
                }
                contenttype = "audio/mp4";
            }
        } else if (is_segment) {
            wav_fmp4_segment_t *seg;
            if (!(protocols & (WAV_PROTOCOL_HLS | WAV_PROTOCOL_DASH))) {
                errstatus = 404;
                errmsg = "HLS/DASH are not enabled for this mount";
            } else {
                for (seg = f->seg_head; seg; seg = seg->next) {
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
        }
        thread_mutex_unlock(&f->lock);
    } else {
        if (is_hls || is_master) {
            if (!(protocols & WAV_PROTOCOL_HLS)) {
                errstatus = 404;
                errmsg = "HLS is not enabled for this mount";
            } else {
                errstatus = 503;
                errmsg = "HLS stream is not ready";
            }
        } else if (is_dash) {
            if (!(protocols & WAV_PROTOCOL_DASH)) {
                errstatus = 404;
                errmsg = "DASH is not enabled for this mount";
            } else {
                errstatus = 503;
                errmsg = "DASH stream is not ready";
            }
        } else if (is_init || is_segment) {
            if (!(protocols & (WAV_PROTOCOL_HLS | WAV_PROTOCOL_DASH))) {
                errstatus = 404;
                errmsg = "HLS/DASH are not enabled for this mount";
            } else {
                errstatus = 503;
                errmsg = "stream is not ready";
            }
        }
    }

    thread_rwlock_unlock(source->shutdown_rwlock);
    avl_tree_unlock(global.source_tree);

    if (errstatus) {
        wav_send_error(client, errstatus, errmsg, is_head);
        return 1;
    }
    if (is_segment && !copy) {
        wav_send_error(client, 404, "segment not found", is_head);
        return 1;
    }
    if ((is_hls || is_master || is_dash) && !text) {
        wav_send_error(client, 500, "could not build manifest", is_head);
        return 1;
    }
    if (is_init && !init_copy) {
        wav_send_error(client, 500, "out of memory", is_head);
        return 1;
    }
    if (text) {
        wav_send_buffer(client, contenttype, (unsigned char *)text, text_len, is_head);
        free(text);
        return 1;
    }
    if (init_copy) {
        wav_send_buffer(client, contenttype, init_copy, init_copy_len, is_head);
        free(init_copy);
        return 1;
    }
    if (copy) {
        wav_send_buffer(client, contenttype, copy, copy_len, is_head);
        free(copy);
        return 1;
    }
    return 0;
}

/* ---- Classic progressive WAV client path --------------------------------- */

static int wav_write_buf_to_client(client_t *client)
{
    return format_generic_write_to_client(client);
}

static void wav_write_buf_to_file(source_t *source, refbuf_t *refbuf)
{
    source_write_dumpfile(source, refbuf->data, refbuf->len);
}

static void wav_free_client_data(client_t *client)
{
    free(client->format_data);
    client->format_data = NULL;
}

static int wav_create_client_data(source_t *source, client_t *client)
{
    wav_state_t *state = source->format->_state;
    unsigned char hdr[512];
    unsigned char *data;
    size_t hdr_len = 0;
    size_t header_len;
    size_t total;

    thread_mutex_lock(&state->lock);
    if (!state->header_ready) {
        thread_mutex_unlock(&state->lock);
        return -1;
    }
    memset(hdr, 0, sizeof(hdr));
    wav_build_header(state, hdr, sizeof(hdr), &hdr_len);
    thread_mutex_unlock(&state->lock);
    if (hdr_len == 0)
        return -1;

    header_len = client->refbuf->len;
    total = header_len + hdr_len;
    data = realloc(client->refbuf->data, total);
    if (!data)
        return -1;
    client->refbuf->data = (char *)data;
    memcpy(client->refbuf->data + header_len, hdr, hdr_len);
    client->refbuf->len = (unsigned int)total;
    client->free_client_data = wav_free_client_data;
    return 0;
}

static refbuf_t *wav_get_buffer(source_t *source)
{
    wav_state_t *state = source->format->_state;
    unsigned char tmp[WAV_READ_CHUNK];

    for (;;) {
        if (!state->header_ready) {
            ssize_t bytes;
            int ret;

            thread_mutex_lock(&state->lock);
            ret = wav_try_parse_header(state);
            if (ret == 1) {
                unsigned int sr = state->sample_rate;
                unsigned int ch = state->channels;
                unsigned int br = state->byte_rate;
                unsigned int bits = state->bits_per_sample;
                unsigned int tag = state->format_tag == 0xFFFE ?
                                   state->sub_format : state->format_tag;
                thread_mutex_unlock(&state->lock);
                stats_event_args(source->mount, "samplerate", "%u", sr);
                stats_event_args(source->mount, "channels", "%u", ch);
                if (br > 0)
                    stats_event_args(source->mount, "bitrate", "%u",
                                     (unsigned int)(br * 8 / 1000));
                ICECAST_LOG_INFO("WAV source %#H: %u Hz, %u ch, %u bit, tag %u",
                                 source->mount, sr, ch, bits, tag);
                wav_fmp4_configure(state, source);
            } else if (ret < 0) {
                thread_mutex_unlock(&state->lock);
                ICECAST_LOG_ERROR("Invalid WAV header from source %#H", source->mount);
                source->running = 0;
                return NULL;
            } else {
                thread_mutex_unlock(&state->lock);
            }

            if (!state->header_ready) {
                if (state->acc_len >= WAV_MAX_HEADER) {
                    ICECAST_LOG_ERROR("WAV header too large from source %#H", source->mount);
                    source->running = 0;
                    return NULL;
                }
                bytes = client_body_read(source->client, (char *)tmp, sizeof(tmp));
                if (bytes <= 0)
                    return NULL;
                source->format->read_bytes += (uint64_t)bytes;
                if (wav_acc_append(state, tmp, (size_t)bytes) < 0) {
                    ICECAST_LOG_ERROR("WAV header overflow from source %#H", source->mount);
                    source->running = 0;
                    return NULL;
                }
                continue;
            }
        }

        /* A fresh RIFF header inside the payload marks a reconnect / header
           re-send on the same source connection.  Consume it like a stream
           start; the fMP4 remuxer turns it into a discontinuity / new DASH
           period while classic clients keep receiving PCM. */
        if (state->acc_len >= 12 &&
            memcmp(state->acc, "RIFF", 4) == 0 &&
            memcmp(state->acc + 8, "WAVE", 4) == 0) {
            thread_mutex_lock(&state->lock);
            state->header_ready = 0;
            state->have_fmt = 0;
            state->fmt_size = 0;
            thread_mutex_unlock(&state->lock);
            continue;
        }

        /* Header consumed: emit block-aligned payload. */
        if (state->acc_len >= state->block_align) {
            size_t n = state->acc_len - (state->acc_len % state->block_align);
            refbuf_t *refbuf;

            if (n > WAV_READ_CHUNK)
                n = WAV_READ_CHUNK - (WAV_READ_CHUNK % state->block_align);
            refbuf = refbuf_new((unsigned int)n);
            if (!refbuf)
                return NULL;
            memcpy(refbuf->data, state->acc, n);
            refbuf->len = (unsigned int)n;
            refbuf->sync_point = 1;
            if (n < state->acc_len)
                memmove(state->acc, state->acc + n, state->acc_len - n);
            state->acc_len -= n;
            wav_fmp4_feed(state, (const unsigned char *)refbuf->data, n);
            return refbuf;
        }

        {
            ssize_t bytes = client_body_read(source->client, (char *)tmp, sizeof(tmp));
            if (bytes <= 0)
                return NULL;
            source->format->read_bytes += (uint64_t)bytes;
            if (wav_acc_append(state, tmp, (size_t)bytes) < 0) {
                ICECAST_LOG_ERROR("WAV buffer overflow from source %#H", source->mount);
                source->running = 0;
                return NULL;
            }
        }
    }
}

static void wav_free_plugin(format_plugin_t *self)
{
    wav_state_t *state = self->_state;

    if (state) {
        if (state->fmp4) {
            wav_fmp4_destroy((wav_fmp4_state_t *)state->fmp4);
            state->fmp4 = NULL;
        }
        thread_mutex_destroy(&state->lock);
        free(state->acc);
        free(state);
    }
    free(self->charset);
    vorbis_comment_clear(&self->vc);
    free(self);
}

int format_wav_get_plugin(source_t *source)
{
    format_plugin_t *plugin;
    wav_state_t *state;
    const char *audioinfo;
    const char *protocols;

    plugin = (format_plugin_t *)calloc(1, sizeof(format_plugin_t));
    if (!plugin)
        return -1;
    state = (wav_state_t *)calloc(1, sizeof(wav_state_t));
    if (!state) {
        free(plugin);
        return -1;
    }
    thread_mutex_create(&state->lock);

    audioinfo = httpp_getvar(source->parser, "ice-audio-info");
    if (audioinfo)
        wav_parse_audio_info(audioinfo, state);

    state->protocols = WAV_PROTOCOL_CLASSIC;
    protocols = httpp_getvar(source->parser, "ice-protocols");
    if (protocols) {
        unsigned int bits = 0;
        const char *p = protocols;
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
            if (len == 7 && !strncasecmp(start, "classic", 7))
                bits |= WAV_PROTOCOL_CLASSIC;
            else if (len == 3 && !strncasecmp(start, "hls", 3))
                bits |= WAV_PROTOCOL_HLS;
            else if (len == 4 && !strncasecmp(start, "dash", 4))
                bits |= WAV_PROTOCOL_DASH;
        }
        state->protocols_seen = 1;
        if (bits)
            state->protocols = bits;
    }

    wav_publish_protocols(source, (unsigned int)state->protocols);

    plugin->type = FORMAT_TYPE_WAV;
    plugin->get_buffer = wav_get_buffer;
    plugin->write_buf_to_client = wav_write_buf_to_client;
    plugin->write_buf_to_file = wav_write_buf_to_file;
    plugin->create_client_data = wav_create_client_data;
    plugin->free_plugin = wav_free_plugin;

    if (igloo_sp_replace("audio/wav", &(plugin->contenttype), igloo_instance) !=
        igloo_ERROR_NONE) {
        ICECAST_LOG_ERROR("Cannot set content type for WAV source %#H",
                          source->mount);
        thread_mutex_destroy(&state->lock);
        free(state);
        free(plugin);
        return -1;
    }

    plugin->_state = state;
    vorbis_comment_init(&plugin->vc);
    source->format = plugin;
    ICECAST_LOG_INFO("WAV source initialized at %#H", source->mount);
    return 0;
}
