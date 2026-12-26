/* Icecast remuxer muxers (fMP4 and WebM) - reusable container writers.
 *
 * Plain C ports of the BUTT streaming muxers (fmp4_mux.cpp / webm_mux.cpp)
 * used by the Icecast remuxer to wrap classic audio streams into
 * HLS/DASH containers without touching the classic output.
 */
#ifndef __REMUX_MUX_H__
#define __REMUX_MUX_H__

#include <stdint.h>
#include <stddef.h>

#define RM_CODEC_OPUS    1
#define RM_CODEC_FLAC    2
#define RM_CODEC_AAC     3
#define RM_CODEC_MP3     4
#define RM_CODEC_VORBIS  5

struct rm_fmp4;

/* fMP4 init + moof/mdat fragments.  Fragment boundaries are ~1 second. */
struct rm_fmp4 *rm_fmp4_create_opus(uint32_t samplerate, int channels,
                                    uint32_t frame_len,
                                    const unsigned char *opus_head, int head_len);
struct rm_fmp4 *rm_fmp4_create_flac(uint32_t samplerate, int channels,
                                    const unsigned char *streaminfo, int streaminfo_len);
struct rm_fmp4 *rm_fmp4_create_aac(uint32_t samplerate, int channels,
                                   uint32_t frame_len,
                                   const unsigned char *asc, int asc_len,
                                   uint32_t bitrate);
struct rm_fmp4 *rm_fmp4_create_mp3(uint32_t samplerate, int channels,
                                   uint32_t frame_len, uint32_t bitrate);
void rm_fmp4_free(struct rm_fmp4 *m);
int  rm_fmp4_add_frame(struct rm_fmp4 *m, const unsigned char *data, int len,
                       uint32_t dur, int sync);
int  rm_fmp4_flush(struct rm_fmp4 *m);
int  rm_fmp4_drain(struct rm_fmp4 *m, unsigned char *out, int max_len);
/* Metadata of the fragment most recently completed by a flush. */
uint64_t rm_fmp4_last_frag_bt(const struct rm_fmp4 *m);
uint32_t rm_fmp4_last_frag_dur(const struct rm_fmp4 *m);

struct rm_webm;

struct rm_webm *rm_webm_create_vorbis(uint32_t samplerate, int channels,
                                      const unsigned char *ident, int ident_len,
                                      const unsigned char *comment, int comment_len,
                                      const unsigned char *setup, int setup_len);
struct rm_webm *rm_webm_create_opus(uint32_t samplerate, int channels,
                                    const unsigned char *opus_head, int head_len);
void rm_webm_free(struct rm_webm *m);
/* Returns 0 on success, 1 on error, 2 when a new Cluster was opened. */
int  rm_webm_add_packet(struct rm_webm *m, const unsigned char *data, int len,
                        int64_t granulepos);
int  rm_webm_drain(struct rm_webm *m, unsigned char *out, int max_len);
int64_t rm_webm_last_tc_ms(const struct rm_webm *m);

#endif
