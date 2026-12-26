/* Icecast
 *
 * This program is distributed under the GNU General Public License, version 2.
 * A copy of this license is included with this source.
 *
 * format_webm_dash.h
 *
 * Live WebM (Vorbis) source format with DASH presentation for Icecast.
 */

#ifndef __FORMAT_WEBM_DASH_H__
#define __FORMAT_WEBM_DASH_H__

#include "icecasttypes.h"

/* Returns non-zero when the source request asks for the WebM segmented
 * formatter (Ice-Protocols contains "hls" or "dash"). */
int format_webm_dash_requested(source_t *source);
int format_webm_dash_get_plugin(source_t *source);
int format_webm_dash_handle_request(client_t *client);
int format_webm_dash_classic_enabled(source_t *source);

#endif  /* __FORMAT_WEBM_DASH_H__ */
