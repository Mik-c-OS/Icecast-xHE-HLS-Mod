/* Icecast generic remuxer: derives HLS/DASH containers (fMP4 / WebM) from
 * classic source streams while leaving the classic stream untouched.
 */
#ifndef __REMUX_H__
#define __REMUX_H__

#include <stdint.h>
#include <stddef.h>

#include "format.h"

#define REMUX_PROTOCOL_CLASSIC  0x01u
#define REMUX_PROTOCOL_HLS      0x02u
#define REMUX_PROTOCOL_DASH     0x04u

struct remux_stream;

unsigned int remux_source_protocols(source_t *source, char *names, size_t names_len);

struct remux_stream *remux_open_opus(format_plugin_t *plugin, source_t *source,
                                     const unsigned char *opus_head, int head_len);
struct remux_stream *remux_open_vorbis(format_plugin_t *plugin, source_t *source,
                                       const unsigned char *ident, int ident_len,
                                       const unsigned char *comment, int comment_len,
                                       const unsigned char *setup, int setup_len,
                                       unsigned channels, uint32_t rate, uint32_t bitrate);
struct remux_stream *remux_open_flac(format_plugin_t *plugin, source_t *source,
                                     const unsigned char *streaminfo, int si_len);
struct remux_stream *remux_open_aac(format_plugin_t *plugin, source_t *source,
                                    const unsigned char *asc, int asc_len, uint32_t bitrate);
struct remux_stream *remux_open_aac_from_adts(format_plugin_t *plugin, source_t *source,
                                              const unsigned char *adts, int len);
struct remux_stream *remux_open_mp3(format_plugin_t *plugin, source_t *source,
                                    uint32_t samplerate, unsigned channels,
                                    uint32_t frame_samples);

void remux_feed_opus(struct remux_stream *rs, const unsigned char *pkt, int len);
void remux_feed_vorbis(struct remux_stream *rs, const unsigned char *pkt, int len, int blocksize);
void remux_feed_flac(struct remux_stream *rs, const unsigned char *frame, int len);
void remux_feed_adts(struct remux_stream *rs, const unsigned char *data, int len);
void remux_feed_mp3(struct remux_stream *rs, const unsigned char *frame, int len, uint32_t samples);
void remux_destroy(void *rs);

int format_remux_handle_request(client_t *client);
int format_remux_classic_enabled(source_t *source);

#endif
