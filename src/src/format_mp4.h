/* Icecast
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 *
 * format_mp4.h
 *
 * fMP4/CMAF source format, HLS and DASH output for Icecast.
 */

#ifndef __FORMAT_MP4_H__
#define __FORMAT_MP4_H__

#include "icecasttypes.h"

/* Protocol bits requested by the source (BUTT sends "Ice-Protocols"). */
#define FORMAT_MP4_PROTOCOL_CLASSIC  0x01u
#define FORMAT_MP4_PROTOCOL_HLS      0x02u
#define FORMAT_MP4_PROTOCOL_DASH     0x04u
#define FORMAT_MP4_PROTOCOL_ALL      (FORMAT_MP4_PROTOCOL_CLASSIC | \
                                      FORMAT_MP4_PROTOCOL_HLS | \
                                      FORMAT_MP4_PROTOCOL_DASH)

int format_mp4_get_plugin(source_t *source);
int format_mp4_handle_request(client_t *client);
int format_mp4_classic_enabled(source_t *source);
int format_mp4_send_classic_denied(client_t *client);

#endif  /* __FORMAT_MP4_H__ */
