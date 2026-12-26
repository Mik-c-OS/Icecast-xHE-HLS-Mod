/* Icecast remuxer muxers (fMP4 and WebM).
 * See remux_mux.h for the license/description.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "remux_mux.h"

/* ------------------------------------------------------------------------- */
/* Shared byte buffer                                                        */
/* ------------------------------------------------------------------------- */

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
    int err;
} rbuf;

static int rb_reserve(rbuf *b, size_t extra)
{
    size_t need, ncap;
    unsigned char *nd;
    if (b->err)
        return 1;
    if (extra > SIZE_MAX - b->len) {
        b->err = 1;
        return 1;
    }
    need = b->len + extra;
    if (need <= b->cap)
        return 0;
    ncap = b->cap ? b->cap : 2048;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            b->err = 1;
            return 1;
        }
        ncap *= 2;
    }
    nd = realloc(b->data, ncap);
    if (!nd) {
        b->err = 1;
        return 1;
    }
    b->data = nd;
    b->cap = ncap;
    return 0;
}

static void rb_put(rbuf *b, const void *src, size_t n)
{
    if (n == 0 || b->err)
        return;
    if (rb_reserve(b, n) != 0)
        return;
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void rb_u8(rbuf *b, unsigned v)
{
    unsigned char c = (unsigned char)v;
    rb_put(b, &c, 1);
}

static void rb_be(rbuf *b, uint64_t v, int n)
{
    int i;
    for (i = n - 1; i >= 0; i--)
        rb_u8(b, (unsigned)((v >> (i * 8)) & 0xff));
}

static void rb_zeros(rbuf *b, int n)
{
    static const unsigned char z[32] = {0};
    while (n > 0) {
        int c = n > 32 ? 32 : n;
        rb_put(b, z, (size_t)c);
        n -= c;
    }
}

static void rb_matrix(rbuf *b)
{
    rb_be(b, 0x00010000, 4); rb_be(b, 0, 4); rb_be(b, 0, 4);
    rb_be(b, 0, 4); rb_be(b, 0x00010000, 4); rb_be(b, 0, 4);
    rb_be(b, 0, 4); rb_be(b, 0, 4); rb_be(b, 0x40000000, 4);
}

/* ------------------------------------------------------------------------- */
/* fMP4 muxer                                                                */
/* ------------------------------------------------------------------------- */

typedef struct rm_sample_tag {
    uint32_t dur;
    uint32_t size;
    uint32_t flags;
} rm_sample_t;

struct rm_fmp4 {
    int codec;
    uint32_t timescale;
    uint32_t frame_len;
    int channels;
    rbuf out;
    size_t out_pos;
    unsigned char *frag;
    size_t frag_len;
    size_t frag_cap;
    rm_sample_t *samples;
    int nsamples;
    int cap_samples;
    uint32_t frag_dur;
    uint64_t next_bt;
    uint32_t seq;
    uint64_t last_frag_bt;
    uint32_t last_frag_dur;
};

/* The fMP4 box helpers use big-endian numbers (same as rb_be). */
static void fb_u16(rbuf *b, uint16_t v) { rb_be(b, v, 2); }
static void fb_u24(rbuf *b, uint32_t v) { rb_be(b, v, 3); }
static void fb_u32(rbuf *b, uint32_t v) { rb_be(b, v, 4); }
static void fb_u64(rbuf *b, uint64_t v) { rb_be(b, v, 8); }
static size_t fb_box_begin(rbuf *b, const char *type)
{
    size_t off = b->len;
    rb_be(b, 0, 4);
    rb_put(b, type, 4);
    return off;
}

static void fb_box_end(rbuf *b, size_t off)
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

static void fb_extlen(rbuf *b, uint32_t len)
{
    rb_u8(b, 0x80 | ((len >> 21) & 0x7f));
    rb_u8(b, 0x80 | ((len >> 14) & 0x7f));
    rb_u8(b, 0x80 | ((len >> 7) & 0x7f));
    rb_u8(b, len & 0x7f);
}

static void fmp4_common_ftyp(rbuf *b)
{
    size_t box = fb_box_begin(b, "ftyp");
    rb_put(b, "iso6", 4);
    fb_u32(b, 0);
    rb_put(b, "iso6", 4);
    rb_put(b, "isom", 4);
    rb_put(b, "cmfc", 4);
    rb_put(b, "mp41", 4);
    rb_put(b, "mp42", 4);
    rb_put(b, "dash", 4);
    fb_box_end(b, box);
}

static void fmp4_common_mvhd(rbuf *b, uint32_t sr)
{
    size_t box = fb_box_begin(b, "mvhd");
    fb_u32(b, 0);
    fb_u32(b, 0); fb_u32(b, 0);
    fb_u32(b, sr);
    fb_u32(b, 0);
    fb_u32(b, 0x00010000);
    fb_u16(b, 0x0100);
    rb_zeros(b, 10);
    rb_matrix(b);
    rb_zeros(b, 24);
    fb_u32(b, 2);
    fb_box_end(b, box);
}

static void fmp4_common_tkhd(rbuf *b)
{
    size_t box = fb_box_begin(b, "tkhd");
    fb_u32(b, 0x00000007);
    fb_u32(b, 0); fb_u32(b, 0);
    fb_u32(b, 1);
    fb_u32(b, 0);
    fb_u32(b, 0);
    rb_zeros(b, 8);
    fb_u16(b, 0); fb_u16(b, 0);
    fb_u16(b, 0x0100); fb_u16(b, 0);
    rb_matrix(b);
    fb_u32(b, 0); fb_u32(b, 0);
    fb_box_end(b, box);
}

static void fmp4_common_mdhd(rbuf *b, uint32_t sr)
{
    size_t box = fb_box_begin(b, "mdhd");
    fb_u32(b, 0);
    fb_u32(b, 0); fb_u32(b, 0);
    fb_u32(b, sr);
    fb_u32(b, 0);
    fb_u16(b, 0x55c4); fb_u16(b, 0);
    fb_box_end(b, box);
}

static void fmp4_common_hdlr(rbuf *b)
{
    size_t box = fb_box_begin(b, "hdlr");
    fb_u32(b, 0);
    fb_u32(b, 0);
    rb_put(b, "soun", 4);
    rb_zeros(b, 12);
    rb_u8(b, 0);
    fb_box_end(b, box);
}

static void fmp4_common_dinf(rbuf *b)
{
    size_t dinf = fb_box_begin(b, "dinf");
    size_t dref = fb_box_begin(b, "dref");
    size_t url;
    fb_u32(b, 0); fb_u32(b, 1);
    url = fb_box_begin(b, "url ");
    fb_u32(b, 1);
    fb_box_end(b, url);
    fb_box_end(b, dref);
    fb_box_end(b, dinf);
}

static void fmp4_common_stbl_empty(rbuf *b)
{
    size_t box = fb_box_begin(b, "stts"); fb_u32(b, 0); fb_u32(b, 0); fb_box_end(b, box);
    box = fb_box_begin(b, "stsc"); fb_u32(b, 0); fb_u32(b, 0); fb_box_end(b, box);
    box = fb_box_begin(b, "stsz"); fb_u32(b, 0); fb_u32(b, 0); fb_u32(b, 0); fb_box_end(b, box);
    box = fb_box_begin(b, "stco"); fb_u32(b, 0); fb_u32(b, 0); fb_box_end(b, box);
}

static void fmp4_common_trex(rbuf *b, uint32_t frame_len)
{
    size_t mvex = fb_box_begin(b, "mvex");
    size_t trex = fb_box_begin(b, "trex");
    fb_u32(b, 0); fb_u32(b, 1); fb_u32(b, 1);
    fb_u32(b, frame_len); fb_u32(b, 0); fb_u32(b, 0);
    fb_box_end(b, trex);
    fb_box_end(b, mvex);
}

static int build_init_opus(struct rm_fmp4 *m, const unsigned char *head, int head_len)
{
    rbuf *b = &m->out;
    size_t ftyp, moov, mvhd, trak, tkhd, mdia, mdhd, hdlr, minf, smhd, dinf;
    size_t stbl, stsd, entry, dops;
    uint32_t sr = m->timescale;
    int channels, mapping, i;

    if (head == NULL || head_len < 19 || memcmp(head, "OpusHead", 8) != 0)
        return 1;
    channels = head[9];
    mapping = head[18];
    if (channels < 1)
        return 1;

    fmp4_common_ftyp(b);
    moov = fb_box_begin(b, "moov");
    fmp4_common_mvhd(b, sr);
    trak = fb_box_begin(b, "trak");
    fmp4_common_tkhd(b);
    mdia = fb_box_begin(b, "mdia");
    fmp4_common_mdhd(b, sr);
    fmp4_common_hdlr(b);
    minf = fb_box_begin(b, "minf");
    smhd = fb_box_begin(b, "smhd"); fb_u32(b, 0); fb_u16(b, 0); fb_u16(b, 0); fb_box_end(b, smhd);
    fmp4_common_dinf(b);
    stbl = fb_box_begin(b, "stbl");
    stsd = fb_box_begin(b, "stsd");
    fb_u32(b, 0); fb_u32(b, 1);
    entry = fb_box_begin(b, "Opus");
    rb_zeros(b, 6);
    fb_u16(b, 1);
    rb_zeros(b, 8);
    fb_u16(b, (uint16_t)channels);
    fb_u16(b, 16);
    fb_u16(b, 0);
    fb_u16(b, 0);
    fb_u32(b, 48000u << 16);
    dops = fb_box_begin(b, "dOps");
    rb_u8(b, 0);
    rb_u8(b, (unsigned)channels);
    fb_u16(b, (uint16_t)(head[10] | (head[11] << 8)));
    fb_u32(b, (uint32_t)head[12] | ((uint32_t)head[13] << 8) |
             ((uint32_t)head[14] << 16) | ((uint32_t)head[15] << 24));
    fb_u16(b, (uint16_t)(head[16] | (head[17] << 8)));
    rb_u8(b, (unsigned)mapping);
    if (mapping != 0) {
        if (head_len < 21 + channels)
            return 1;
        rb_u8(b, head[19]);
        rb_u8(b, head[20]);
        for (i = 0; i < channels; i++)
            rb_u8(b, head[21 + i]);
    }
    fb_box_end(b, dops);
    fb_box_end(b, entry);
    fb_box_end(b, stsd);
    fmp4_common_stbl_empty(b);
    fb_box_end(b, stbl);
    fb_box_end(b, minf);
    fb_box_end(b, mdia);
    fb_box_end(b, trak);
    fmp4_common_trex(b, m->frame_len);
    fb_box_end(b, moov);
    return b->err ? 1 : 0;
}

static int build_init_flac(struct rm_fmp4 *m, const unsigned char *si, int si_len)
{
    rbuf *b = &m->out;
    size_t moov, trak, mdia, minf, smhd, stbl, stsd, entry, dfla;
    uint32_t sr;
    unsigned int channels, bps;

    if (si == NULL || si_len != 34)
        return 1;
    sr = ((uint32_t)si[10] << 12) | ((uint32_t)si[11] << 4) | ((uint32_t)si[12] >> 4);
    channels = (unsigned int)(((si[12] >> 1) & 0x07) + 1);
    bps = (unsigned int)((((si[12] & 0x01) << 4) | ((si[13] >> 4) & 0x0f)) + 1);
    if (sr == 0)
        return 1;
    m->timescale = sr;
    m->channels = (int)channels;

    fmp4_common_ftyp(b);
    moov = fb_box_begin(b, "moov");
    fmp4_common_mvhd(b, sr);
    trak = fb_box_begin(b, "trak");
    fmp4_common_tkhd(b);
    mdia = fb_box_begin(b, "mdia");
    fmp4_common_mdhd(b, sr);
    fmp4_common_hdlr(b);
    minf = fb_box_begin(b, "minf");
    smhd = fb_box_begin(b, "smhd"); fb_u32(b, 0); fb_u16(b, 0); fb_u16(b, 0); fb_box_end(b, smhd);
    fmp4_common_dinf(b);
    stbl = fb_box_begin(b, "stbl");
    stsd = fb_box_begin(b, "stsd");
    fb_u32(b, 0); fb_u32(b, 1);
    entry = fb_box_begin(b, "fLaC");
    rb_zeros(b, 6);
    fb_u16(b, 1);
    rb_zeros(b, 8);
    fb_u16(b, (uint16_t)channels);
    fb_u16(b, (uint16_t)bps);
    fb_u16(b, 0);
    fb_u16(b, 0);
    fb_u32(b, sr << 16);
    dfla = fb_box_begin(b, "dfLa");
    fb_u32(b, 0);
    rb_u8(b, 0x80);
    fb_u24(b, 34);
    rb_put(b, si, 34);
    fb_box_end(b, dfla);
    fb_box_end(b, entry);
    fb_box_end(b, stsd);
    fmp4_common_stbl_empty(b);
    fb_box_end(b, stbl);
    fb_box_end(b, minf);
    fb_box_end(b, mdia);
    fb_box_end(b, trak);
    fmp4_common_trex(b, m->frame_len);
    fb_box_end(b, moov);
    return b->err ? 1 : 0;
}

static int build_init_mp4a(struct rm_fmp4 *m, const unsigned char *asc, int asc_len,
                           uint32_t bitrate, int mp3)
{
    rbuf *b = &m->out;
    size_t moov, trak, mdia, minf, smhd, stbl, stsd, entry, esds;
    uint32_t sr = m->timescale;
    unsigned int channels = (unsigned int)m->channels;

    if (sr == 0 || channels < 1)
        return 1;
    fmp4_common_ftyp(b);
    moov = fb_box_begin(b, "moov");
    fmp4_common_mvhd(b, sr);
    trak = fb_box_begin(b, "trak");
    fmp4_common_tkhd(b);
    mdia = fb_box_begin(b, "mdia");
    fmp4_common_mdhd(b, sr);
    fmp4_common_hdlr(b);
    minf = fb_box_begin(b, "minf");
    smhd = fb_box_begin(b, "smhd"); fb_u32(b, 0); fb_u16(b, 0); fb_u16(b, 0); fb_box_end(b, smhd);
    fmp4_common_dinf(b);
    stbl = fb_box_begin(b, "stbl");
    stsd = fb_box_begin(b, "stsd");
    fb_u32(b, 0); fb_u32(b, 1);
    entry = fb_box_begin(b, "mp4a");
    rb_zeros(b, 6);
    fb_u16(b, 1);
    rb_zeros(b, 8);
    fb_u16(b, (uint16_t)channels);
    fb_u16(b, 16);
    fb_u16(b, 0);
    fb_u16(b, 0);
    fb_u32(b, sr << 16);
    esds = fb_box_begin(b, "esds");
    fb_u32(b, 0);
    rb_u8(b, 0x03);
    if (mp3)
        fb_extlen(b, 27);
    else
        fb_extlen(b, (uint32_t)(32 + asc_len));
    fb_u16(b, 0);
    rb_u8(b, 0);
    rb_u8(b, 0x04);
    if (mp3)
        fb_extlen(b, 13);
    else
        fb_extlen(b, (uint32_t)(18 + asc_len));
    if (mp3)
        rb_u8(b, sr <= 24000u ? 0x69 : 0x6B);
    else
        rb_u8(b, 0x40);
    rb_u8(b, 0x15);
    rb_u8(b, 0); fb_u16(b, 0);
    fb_u32(b, mp3 ? 0 : bitrate);
    fb_u32(b, mp3 ? 0 : bitrate);
    if (!mp3 && asc != NULL && asc_len > 0) {
        rb_u8(b, 0x05);
        fb_extlen(b, (uint32_t)asc_len);
        rb_put(b, asc, (size_t)asc_len);
    }
    rb_u8(b, 0x06);
    fb_extlen(b, 1);
    rb_u8(b, 0x02);
    fb_box_end(b, esds);
    fb_box_end(b, entry);
    fb_box_end(b, stsd);
    fmp4_common_stbl_empty(b);
    fb_box_end(b, stbl);
    fb_box_end(b, minf);
    fb_box_end(b, mdia);
    fb_box_end(b, trak);
    fmp4_common_trex(b, m->frame_len);
    fb_box_end(b, moov);
    return b->err ? 1 : 0;
}

static struct rm_fmp4 *rm_fmp4_alloc(int codec, uint32_t samplerate, int channels, uint32_t frame_len)
{
    struct rm_fmp4 *m;
    if (samplerate == 0 || channels < 1)
        return NULL;
    m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->codec = codec;
    m->timescale = samplerate;
    m->frame_len = frame_len;
    m->channels = channels;
    m->seq = 1;
    return m;
}

struct rm_fmp4 *rm_fmp4_create_opus(uint32_t samplerate, int channels, uint32_t frame_len,
                                    const unsigned char *opus_head, int head_len)
{
    struct rm_fmp4 *m = rm_fmp4_alloc(RM_CODEC_OPUS, samplerate, channels, frame_len);
    if (!m) return NULL;
    if (build_init_opus(m, opus_head, head_len) != 0) { rm_fmp4_free(m); return NULL; }
    return m;
}

struct rm_fmp4 *rm_fmp4_create_flac(uint32_t samplerate, int channels,
                                    const unsigned char *streaminfo, int streaminfo_len)
{
    struct rm_fmp4 *m = rm_fmp4_alloc(RM_CODEC_FLAC, samplerate, channels, 0);
    if (!m) return NULL;
    if (build_init_flac(m, streaminfo, streaminfo_len) != 0) { rm_fmp4_free(m); return NULL; }
    return m;
}

struct rm_fmp4 *rm_fmp4_create_aac(uint32_t samplerate, int channels, uint32_t frame_len,
                                   const unsigned char *asc, int asc_len, uint32_t bitrate)
{
    struct rm_fmp4 *m;
    if (asc == NULL || asc_len <= 0) return NULL;
    m = rm_fmp4_alloc(RM_CODEC_AAC, samplerate, channels, frame_len);
    if (!m) return NULL;
    if (build_init_mp4a(m, asc, asc_len, bitrate, 0) != 0) { rm_fmp4_free(m); return NULL; }
    return m;
}

struct rm_fmp4 *rm_fmp4_create_mp3(uint32_t samplerate, int channels, uint32_t frame_len,
                                   uint32_t bitrate)
{
    struct rm_fmp4 *m = rm_fmp4_alloc(RM_CODEC_MP3, samplerate, channels, frame_len);
    if (!m) return NULL;
    if (build_init_mp4a(m, NULL, 0, bitrate, 1) != 0) { rm_fmp4_free(m); return NULL; }
    return m;
}

void rm_fmp4_free(struct rm_fmp4 *m)
{
    if (!m) return;
    free(m->out.data);
    free(m->frag);
    free(m->samples);
    free(m);
}

static int flush_fragment(struct rm_fmp4 *m)
{
    rbuf moof = {0};
    size_t box, mfhd, traf, tfhd, tfdt, trun, data_off_pos;
    uint32_t data_offset;
    int i;

    if (m->nsamples <= 0)
        return 0;
    box = fb_box_begin(&moof, "moof");
    mfhd = fb_box_begin(&moof, "mfhd");
    fb_u32(&moof, 0);
    fb_u32(&moof, m->seq++);
    fb_box_end(&moof, mfhd);

    traf = fb_box_begin(&moof, "traf");
    tfhd = fb_box_begin(&moof, "tfhd");
    fb_u32(&moof, 0x00020000);
    fb_u32(&moof, 1);
    fb_box_end(&moof, tfhd);

    tfdt = fb_box_begin(&moof, "tfdt");
    fb_u32(&moof, 0x01000000);
    fb_u64(&moof, m->next_bt);
    fb_box_end(&moof, tfdt);

    trun = fb_box_begin(&moof, "trun");
    fb_u32(&moof, 0x00000701);
    fb_u32(&moof, (uint32_t)m->nsamples);
    data_off_pos = moof.len;
    fb_u32(&moof, 0);
    for (i = 0; i < m->nsamples; i++) {
        fb_u32(&moof, m->samples[i].dur);
        fb_u32(&moof, m->samples[i].size);
        fb_u32(&moof, m->samples[i].flags);
    }
    fb_box_end(&moof, trun);
    fb_box_end(&moof, traf);
    fb_box_end(&moof, box);

    if (moof.err || moof.data == NULL) {
        free(moof.data);
        return 1;
    }
    data_offset = (uint32_t)moof.len + 8;
    moof.data[data_off_pos + 0] = (unsigned char)(data_offset >> 24);
    moof.data[data_off_pos + 1] = (unsigned char)(data_offset >> 16);
    moof.data[data_off_pos + 2] = (unsigned char)(data_offset >> 8);
    moof.data[data_off_pos + 3] = (unsigned char)data_offset;

    rb_put(&m->out, moof.data, moof.len);
    free(moof.data);
    fb_u32(&m->out, (uint32_t)(8 + m->frag_len));
    rb_put(&m->out, "mdat", 4);
    rb_put(&m->out, m->frag, m->frag_len);

    m->last_frag_bt = m->next_bt;
    m->last_frag_dur = m->frag_dur;
    m->next_bt += m->frag_dur;
    m->frag_len = 0;
    m->nsamples = 0;
    m->frag_dur = 0;
    return m->out.err ? 1 : 0;
}

int rm_fmp4_add_frame(struct rm_fmp4 *m, const unsigned char *data, int len,
                      uint32_t dur, int sync)
{
    if (m == NULL || data == NULL || len <= 0)
        return 0;
    if (dur == 0)
        dur = m->frame_len != 0 ? m->frame_len : m->timescale / 25;
    if (m->nsamples > 0 && m->frag_dur + dur > m->timescale) {
        if (flush_fragment(m) != 0)
            return 1;
    }
    if (m->nsamples >= m->cap_samples) {
        int ncap = m->cap_samples > 0 ? m->cap_samples * 2 : 64;
        rm_sample_t *ns = realloc(m->samples, (size_t)ncap * sizeof(*ns));
        if (!ns) return 1;
        m->samples = ns;
        m->cap_samples = ncap;
    }
    if (m->frag_len + (size_t)len > m->frag_cap) {
        size_t ncap = m->frag_cap > 0 ? m->frag_cap : 8192;
        unsigned char *nf;
        while (ncap < m->frag_len + (size_t)len) {
            if (ncap > SIZE_MAX / 2) return 1;
            ncap *= 2;
        }
        nf = realloc(m->frag, ncap);
        if (!nf) return 1;
        m->frag = nf;
        m->frag_cap = ncap;
    }
    memcpy(m->frag + m->frag_len, data, (size_t)len);
    m->frag_len += (size_t)len;
    m->samples[m->nsamples].dur = dur;
    m->samples[m->nsamples].size = (uint32_t)len;
    m->samples[m->nsamples].flags = sync ? 0x02000000u : 0x01010000u;
    m->nsamples++;
    m->frag_dur += dur;
    return 0;
}

int rm_fmp4_flush(struct rm_fmp4 *m)
{
    return m == NULL ? 0 : flush_fragment(m);
}

int rm_fmp4_drain(struct rm_fmp4 *m, unsigned char *out, int max_len)
{
    size_t avail, n;
    if (m == NULL || out == NULL || max_len <= 0)
        return 0;
    avail = m->out.len - m->out_pos;
    if (avail == 0)
        return 0;
    n = avail < (size_t)max_len ? avail : (size_t)max_len;
    memcpy(out, m->out.data + m->out_pos, n);
    m->out_pos += n;
    if (m->out_pos >= m->out.len) {
        m->out.len = 0;
        m->out_pos = 0;
    }
    return (int)n;
}

uint64_t rm_fmp4_last_frag_bt(const struct rm_fmp4 *m) { return m ? m->last_frag_bt : 0; }
uint32_t rm_fmp4_last_frag_dur(const struct rm_fmp4 *m) { return m ? m->last_frag_dur : 0; }

/* ------------------------------------------------------------------------- */
/* WebM (Matroska/EBML) muxer                                                */
/* ------------------------------------------------------------------------- */

#define RM_WEBM_CLUSTER_MS 2000

struct rm_webm {
    int samplerate;
    int channels;
    int64_t last_tc;
    int64_t cluster_start_ms;
    int cluster_open;
    rbuf out;
    size_t out_pos;
};

/* EBML element IDs and helpers (IDs are stored big-endian, size is a vint). */
static int wb_size_len(uint64_t v)
{
    int n = 1;
    while (n < 8 && v >= (((uint64_t)1 << (7 * n)) - 1))
        n++;
    return n;
}

static void wb_size(rbuf *b, uint64_t v)
{
    int n = wb_size_len(v);
    uint64_t marker = (uint64_t)1 << (7 * n);
    rb_be(b, marker | v, n);
}

static void wb_unknown_size(rbuf *b)
{
    int i;
    rb_u8(b, 0x01);
    for (i = 0; i < 7; i++)
        rb_u8(b, 0xff);
}

static int wb_id_len(uint32_t id)
{
    if (id >= 0x01000000u) return 4;
    if (id >= 0x00010000u) return 3;
    if (id >= 0x00000100u) return 2;
    return 1;
}

static void wb_elem(rbuf *b, uint32_t id, const void *data, size_t len)
{
    rb_be(b, id, wb_id_len(id));
    wb_size(b, (uint64_t)len);
    rb_put(b, data, len);
}

static void wb_elem_buf(rbuf *b, uint32_t id, const rbuf *child)
{
    if (child->err) {
        b->err = 1;
        return;
    }
    wb_elem(b, id, child->data, child->len);
}

static void wb_uint_elem(rbuf *b, uint32_t id, uint64_t v)
{
    unsigned char c[8];
    int n = 1, i;
    while (n < 8 && v >= ((uint64_t)1 << (8 * n)))
        n++;
    for (i = 0; i < n; i++)
        c[i] = (unsigned char)((v >> ((n - 1 - i) * 8)) & 0xff);
    wb_elem(b, id, c, (size_t)n);
}

static void wb_str_elem(rbuf *b, uint32_t id, const char *s)
{
    wb_elem(b, id, s, strlen(s));
}

static void wb_float_elem(rbuf *b, uint32_t id, double v)
{
    uint64_t bits;
    unsigned char c[8];
    int i;
    memcpy(&bits, &v, sizeof(bits));
    for (i = 0; i < 8; i++)
        c[i] = (unsigned char)((bits >> ((7 - i) * 8)) & 0xff);
    wb_elem(b, id, c, 8);
}

static void wb_xiph_lace_size(rbuf *b, size_t size)
{
    while (size >= 255) {
        rb_u8(b, 255);
        size -= 255;
    }
    rb_u8(b, (unsigned)size);
}

static struct rm_webm *rm_webm_create_generic(uint32_t samplerate, int channels,
                                              const char *codec_id,
                                              const unsigned char *priv_data, int priv_len,
                                              uint64_t codec_delay_ns,
                                              uint64_t seek_preroll_ns,
                                              uint32_t default_duration_ns)
{
    struct rm_webm *m;
    rbuf ebml = {0}, info = {0}, tracks = {0}, entry = {0}, audio = {0};

    if (samplerate == 0 || channels < 1 || codec_id == NULL ||
        (priv_len > 0 && priv_data == NULL) || priv_len < 0)
        return NULL;
    m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->samplerate = (int)samplerate;
    m->channels = channels;
    m->last_tc = -1;

    wb_uint_elem(&ebml, 0x4286, 1);
    wb_uint_elem(&ebml, 0x42F7, 1);
    wb_uint_elem(&ebml, 0x42F2, 4);
    wb_uint_elem(&ebml, 0x42F3, 8);
    wb_str_elem(&ebml, 0x4282, "webm");
    wb_uint_elem(&ebml, 0x4287, 4);
    wb_uint_elem(&ebml, 0x4285, 2);
    wb_elem_buf(&m->out, 0x1A45DFA3, &ebml);

    rb_be(&m->out, 0x18538067, 4);
    wb_unknown_size(&m->out);

    wb_uint_elem(&info, 0x2AD7B1, 1000000);
    wb_float_elem(&info, 0x4489, 0.0);
    wb_str_elem(&info, 0x4D80, "BUTT");
    wb_str_elem(&info, 0x5741, "BUTT");
    wb_elem_buf(&m->out, 0x1549A966, &info);

    wb_uint_elem(&entry, 0xD7, 1);
    wb_uint_elem(&entry, 0x73C5, 1);
    wb_uint_elem(&entry, 0x83, 2);
    wb_uint_elem(&entry, 0x9C, 0);
    wb_str_elem(&entry, 0x22B59C, "und");
    wb_str_elem(&entry, 0x86, codec_id);
    if (priv_data != NULL && priv_len > 0)
        wb_elem(&entry, 0x63A2, priv_data, (size_t)priv_len);
    if (codec_delay_ns > 0)
        wb_uint_elem(&entry, 0x56AA, codec_delay_ns);
    if (seek_preroll_ns > 0)
        wb_uint_elem(&entry, 0x56BB, seek_preroll_ns);
    if (default_duration_ns > 0)
        wb_uint_elem(&entry, 0x23E383, default_duration_ns);
    wb_float_elem(&audio, 0xB5, (double)samplerate);
    wb_uint_elem(&audio, 0x9F, (uint64_t)channels);
    wb_elem_buf(&entry, 0xE1, &audio);
    wb_elem_buf(&tracks, 0xAE, &entry);
    wb_elem_buf(&m->out, 0x1654AE6B, &tracks);

    free(ebml.data); free(info.data); free(tracks.data); free(entry.data); free(audio.data);
    if (m->out.err) {
        rm_webm_free(m);
        return NULL;
    }
    return m;
}

struct rm_webm *rm_webm_create_vorbis(uint32_t samplerate, int channels,
                                      const unsigned char *ident, int ident_len,
                                      const unsigned char *comment, int comment_len,
                                      const unsigned char *setup, int setup_len)
{
    rbuf priv = {0};
    struct rm_webm *m;
    if (ident == NULL || comment == NULL || setup == NULL ||
        ident_len <= 0 || comment_len <= 0 || setup_len <= 0)
        return NULL;
    rb_u8(&priv, 2);
    wb_xiph_lace_size(&priv, (size_t)ident_len);
    wb_xiph_lace_size(&priv, (size_t)comment_len);
    rb_put(&priv, ident, (size_t)ident_len);
    rb_put(&priv, comment, (size_t)comment_len);
    rb_put(&priv, setup, (size_t)setup_len);
    if (priv.err) {
        free(priv.data);
        return NULL;
    }
    m = rm_webm_create_generic(samplerate, channels, "A_VORBIS",
                               priv.data, (int)priv.len, 0, 0, 0);
    free(priv.data);
    return m;
}

struct rm_webm *rm_webm_create_opus(uint32_t samplerate, int channels,
                                    const unsigned char *opus_head, int head_len)
{
    uint64_t delay_ns = 0;
    if (opus_head != NULL && head_len >= 12 && memcmp(opus_head, "OpusHead", 8) == 0) {
        uint32_t preskip = (uint32_t)opus_head[10] | ((uint32_t)opus_head[11] << 8);
        delay_ns = ((uint64_t)preskip * 1000000000ULL) / 48000ULL;
    }
    return rm_webm_create_generic(samplerate, channels, "A_OPUS",
                                  opus_head, head_len, delay_ns, 80000000ULL, 0);
}

void rm_webm_free(struct rm_webm *m)
{
    if (!m) return;
    free(m->out.data);
    free(m);
}

int rm_webm_add_packet(struct rm_webm *m, const unsigned char *data, int len,
                       int64_t granulepos)
{
    int64_t tc_ms;
    int opened = 0;
    rbuf block = {0};

    if (m == NULL || data == NULL || len <= 0)
        return 1;
    if (m->last_tc < 0)
        tc_ms = 0;
    else
        tc_ms = m->last_tc;
    if (granulepos < 0) {
        m->last_tc = tc_ms;
    } else {
        int64_t end_ms = (granulepos * 1000 + m->samplerate / 2) / m->samplerate;
        if (end_ms < tc_ms)
            end_ms = tc_ms;
        m->last_tc = end_ms;
    }
    if (!m->cluster_open || tc_ms - m->cluster_start_ms >= RM_WEBM_CLUSTER_MS) {
        rb_be(&m->out, 0x1F43B675, 4);
        wb_unknown_size(&m->out);
        wb_uint_elem(&m->out, 0xE7, (uint64_t)tc_ms);
        m->cluster_start_ms = tc_ms;
        m->cluster_open = 1;
        opened = 1;
    }
    {
        int64_t rel = tc_ms - m->cluster_start_ms;
        if (rel < 0) rel = 0;
        if (rel > 32000) rel = 32000;
        rb_u8(&block, 0x81);
        rb_be(&block, (uint64_t)rel, 2);
        rb_u8(&block, 0x80);
        rb_put(&block, data, (size_t)len);
        if (block.err) {
            free(block.data);
            return 1;
        }
        wb_elem(&m->out, 0xA3, block.data, block.len);
        free(block.data);
    }
    if (m->out.err)
        return 1;
    return opened ? 2 : 0;
}

int rm_webm_drain(struct rm_webm *m, unsigned char *out, int max_len)
{
    size_t avail, n;
    if (m == NULL || out == NULL || max_len <= 0)
        return 0;
    avail = m->out.len - m->out_pos;
    if (avail == 0)
        return 0;
    n = avail < (size_t)max_len ? avail : (size_t)max_len;
    memcpy(out, m->out.data + m->out_pos, n);
    m->out_pos += n;
    if (m->out_pos >= m->out.len) {
        m->out.len = 0;
        m->out_pos = 0;
    }
    return (int)n;
}

int64_t rm_webm_last_tc_ms(const struct rm_webm *m)
{
    if (m == NULL || m->last_tc < 0)
        return 0;
    return m->last_tc;
}
