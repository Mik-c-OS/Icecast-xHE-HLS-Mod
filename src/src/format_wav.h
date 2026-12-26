/* Icecast
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 *
 * format_wav.h
 *
 * Uncompressed WAV (RIFF/PCM/IEEE float) live source handler.
 */

#ifndef __FORMAT_WAV_H__
#define __FORMAT_WAV_H__

struct source_tag;
struct _client_tag;

int format_wav_get_plugin(struct source_tag *source);
int format_wav_handle_request(struct _client_tag *client);
int format_wav_classic_enabled(struct source_tag *source);

#endif /* __FORMAT_WAV_H__ */
