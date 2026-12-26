<!-- Icecast status page (based on Icecast 2.5.0 web/status.xsl,
     GPL-2.0) with HLS/CMAF/xHE web player extension. -->
<xsl:stylesheet xmlns:xsl="http://www.w3.org/1999/XSL/Transform" version="1.0">
    <xsl:include href="includes/web-page.xsl"/>
    <xsl:include href="includes/player.xsl"/>
    <xsl:include href="includes/playlist.xsl"/>
    <xsl:variable name="title">Status</xsl:variable>
    <xsl:template name="content">
        <!--mount point stats-->
        <h2>Status</h2>
        <xsl:choose>
            <xsl:when test="source">
                <xsl:for-each select="source">
                    <xsl:choose>
                        <xsl:when test="listeners">
                            <section class="box">
                                <h3 class="box_title">
                                    <code class="stream-pill stream-mount" data-role="mount"><xsl:value-of select="@mount" /></code>
                                    <xsl:if test="server_name">
                                        <span class="stream-pill stream-name" data-role="name"><xsl:value-of select="server_name" /></span>
                                    </xsl:if>
                                    <xsl:if test="bitrate">
                                        <span class="stream-pill stream-bitrate" data-role="bitrate"><xsl:value-of select="bitrate" /> kbps</span>
                                    </xsl:if>
                                    <span class="stream-pill stream-state" data-role="state">Bereit</span>
                                </h3>
                                <xsl:call-template name="player" />

                                <!-- Stream info and stats (collapsible, collapsed by default) -->
                                <details class="further-info">
                                    <summary><h4>Further information</h4></summary>
                                    <div class="mountcont">
                                    <table class="table-keys">
                                        <tbody>
                                            <xsl:if test="server_name">
                                                <tr>
                                                    <td>Stream Name:</td>
                                                    <td><xsl:value-of select="server_name" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="server_description">
                                                <tr>
                                                    <td>Stream Description:</td>
                                                    <td><xsl:value-of select="server_description" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="server_type">
                                                <tr>
                                                    <td>Content Type:</td>
                                                    <td><xsl:value-of select="server_type" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="mp4_protocols">
                                                <tr>
                                                    <td>Streaming protocols:</td>
                                                    <td class="streamstats"><xsl:value-of select="mp4_protocols" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="stream_start">
                                                <tr>
                                                    <td>Stream started:</td>
                                                    <td class="streamstats"><xsl:value-of select="stream_start" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="bitrate">
                                                <tr>
                                                    <td>Bitrate:</td>
                                                    <td class="streamstats"><xsl:value-of select="bitrate" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="quality">
                                                <tr>
                                                    <td>Quality:</td>
                                                    <td class="streamstats"><xsl:value-of select="quality" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="video_quality">
                                                <tr>
                                                    <td>Video Quality:</td>
                                                    <td class="streamstats"><xsl:value-of select="video_quality" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="frame_size">
                                                <tr>
                                                    <td>Framesize:</td>
                                                    <td class="streamstats"><xsl:value-of select="frame_size" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="frame_rate">
                                                <tr>
                                                    <td>Framerate:</td>
                                                    <td class="streamstats"><xsl:value-of select="frame_rate" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="listeners">
                                                <tr>
                                                    <td>Listeners (current):</td>
                                                    <td class="streamstats" data-role="listeners"><xsl:value-of select="listeners" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="listener_peak">
                                                <tr>
                                                    <td>Listeners (peak):</td>
                                                    <td class="streamstats"><xsl:value-of select="listener_peak" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="genre">
                                                <tr>
                                                    <td>Genre:</td>
                                                    <td class="streamstats"><xsl:value-of select="genre" /></td>
                                                </tr>
                                            </xsl:if>
                                            <xsl:if test="server_url">
                                                <tr>
                                                    <td>Stream URL:</td>
                                                    <td class="streamstats">
                                                        <a href="{server_url}"><xsl:value-of select="server_url" /></a>
                                                    </td>
                                                </tr>
                                            </xsl:if>
                                            <tr>
                                                <td>Currently playing:</td>
                                                <td class="streamstats"><xsl:value-of select="display-title" /></td>
                                            </tr>
                                        </tbody>
                                    </table>
                                    <!-- Extra playlist -->
                                    <xsl:call-template name="playlist" />
                                    </div>
                                </details>
                            </section>
                        </xsl:when>
                        <xsl:otherwise>
                            <h3><xsl:value-of select="@mount" /> - Not Connected</h3>
                        </xsl:otherwise>
                    </xsl:choose>
                </xsl:for-each>
            </xsl:when>
            <xsl:otherwise>
                <aside class="info">
                    <strong>No mounts!</strong> There are no active mountpoints.
                </aside>
            </xsl:otherwise>
        </xsl:choose>

        <!-- Aggregated playlists at the bottom: one Global box bundling direct
             links (M3U/XSPF), HLS playlists (M3U with /hls.m3u8 links) and
             DASH manifests (M3U with /manifest.mpd links). -->
        <xsl:variable name="globalName">
            <xsl:choose>
                <xsl:when test="server_name"><xsl:value-of select="server_name" /></xsl:when>
                <xsl:when test="server_id"><xsl:value-of select="server_id" /></xsl:when>
                <xsl:when test="host"><xsl:value-of select="host" /></xsl:when>
                <xsl:otherwise>Icecast Server</xsl:otherwise>
            </xsl:choose>
        </xsl:variable>
        <xsl:variable name="classicSources" select="source[(not(mp4_protocols) or contains(mp4_protocols, 'classic')) and (not(mp4_ready) or mp4_ready != '0' or content-type = 'audio/webm')]" />
        <xsl:variable name="hlsSources" select="source[contains(mp4_protocols, 'hls') and mp4_ready = '1']" />
        <xsl:variable name="dashSources" select="source[contains(mp4_protocols, 'dash') and mp4_ready = '1']" />

        <section class="box playlist-bundle" data-role="bundle-global">
            <h3 class="box_title">
                <code class="stream-pill stream-mount" data-role="bundle">Global</code>
                <span class="stream-pill stream-name" data-role="name"><xsl:value-of select="$globalName" /></span>
                <span class="stream-pill stream-state" data-role="state">
                    <xsl:choose>
                        <xsl:when test="$classicSources or $hlsSources or $dashSources">Bereit</xsl:when>
                        <xsl:otherwise>Nicht bereit</xsl:otherwise>
                    </xsl:choose>
                </span>
            </h3>
            <xsl:if test="$classicSources or $hlsSources or $dashSources">
                <div class="playlist-bundle-links">
                    <ul class="playlists">
                        <xsl:if test="$classicSources">
                            <li><a href="/playlist.m3u" title="Direktlinks als M3U">M3U</a></li>
                            <li><a href="/playlist.xspf" title="Direktlinks als XSPF">XSPF</a></li>
                        </xsl:if>
                        <xsl:if test="$hlsSources">
                            <li><a href="/playlist-hls.m3u" title="HLS-Playlists (/hls.m3u8) als M3U">HLS</a></li>
                        </xsl:if>
                        <xsl:if test="$dashSources">
                            <li><a href="/playlist-dash.m3u" title="DASH-Manifeste (/manifest.mpd) als M3U">DASH</a></li>
                        </xsl:if>
                    </ul>
                </div>
            </xsl:if>
        </section>

        <!-- HLS/CMAF/xHE web player extension: capability detection, native/MSE fallback,
             auto-stop, live status and reconnect (progressive enhancement). -->
        <script type="text/javascript"><![CDATA[
          (function () {
            const XHE_CODEC = 'audio/mp4; codecs="mp4a.40.42"';
            const MP3_TYPE = 'audio/mpeg';
            const HLS_TYPES = ['application/vnd.apple.mpegurl', 'application/x-mpegURL'];
            // MSE-Puffer: ~10 s vor der Live-Kante halten; erst ab 15 s wird
            // zurueckgesprungen (verhindert wandernde Latenz, laesst Jitter zu).
            const MSE_BUFFER_TARGET_S = 10;
            const MSE_BUFFER_MAX_S = 15;
            const players = Array.from(document.querySelectorAll('audio[data-mount]'));

            function isManagedType(ctype) {
              const c = (ctype || '').trim().toLowerCase();
              return c !== '' && (c.indexOf('mp4') !== -1 || c.indexOf('mpeg') !== -1 ||
                c.indexOf('aac') !== -1 || c.indexOf('ogg') !== -1 ||
                c.indexOf('webm') !== -1 || c.indexOf('wav') !== -1);
            }

            function mseMp3Supported() {
              try {
                return !!(window.MediaSource && MediaSource.isTypeSupported(MP3_TYPE));
              } catch (e) {
                return false;
              }
            }

            function normMount(m) {
              if (!m) return '';
              return m.startsWith('/') ? m : '/' + m;
            }

            function absUrl(path) {
              try { return new URL(path, window.location.href).href; } catch (e) { return path; }
            }

            function setState(audio, text) {
              const card = audio.closest('.box');
              const badge = card ? card.querySelector('[data-role="state"]') : null;
              if (badge) badge.textContent = text;
            }

            function setDiag(audio, text) {
              const card = audio.closest('.box');
              const diag = card ? card.querySelector('[data-role="diag"]') : null;
              const box = diag ? diag.closest('.stream-diag-details') : null;
              if (diag) diag.textContent = text;
              if (box) box.hidden = !text;
            }

            function clearWatchdog(audio) {
              if (audio.__startTimer) {
                clearTimeout(audio.__startTimer);
                audio.__startTimer = null;
              }
            }

            function clearMse(audio) {
              if (audio.__mseTimer) {
                clearInterval(audio.__mseTimer);
                audio.__mseTimer = null;
              }
              if (audio.__mp3Reader) {
                try { audio.__mp3Reader.cancel(); } catch (e) {}
                audio.__mp3Reader = null;
              }
              if (audio.__mseAbort) {
                try { audio.__mseAbort.abort(); } catch (e) {}
                audio.__mseAbort = null;
              }
              if (audio.__mseUrl) {
                try { URL.revokeObjectURL(audio.__mseUrl); } catch (e) {}
                audio.__mseUrl = null;
              }
              audio.__mse = null;
              audio.__mseStarting = false;
              audio.__mseSb = null;
              audio.__idleMse = null;
              audio.__mseBufferedS = 0;
              audio.__msePlayStarted = false;
            }

            function stopPlayer(audio, reason) {
              if (audio.__stopped) return;
              // Merken, dass absichtlich gestoppt wurde: das durch load()
              // ausgeloeste abort/error/stalled-Event soll den Grund nicht
              // ueberschreiben.
              audio.__intentionalStop = true;
              audio.__stopped = true;
              audio.__started = false;
              audio.__stopReason = reason || 'Automatisch gestoppt';
              clearWatchdog(audio);
              clearMse(audio);
              try {
                audio.pause();
                audio.removeAttribute('src');
                audio.load();
              } catch (e) {}
              setState(audio, audio.__stopReason);
            }

            async function fetchResult(url, timeoutMs) {
              try {
                const ctl = new AbortController();
                const timer = setTimeout(() => ctl.abort(), timeoutMs || 2500);
                const res = await fetch(absUrl(url), { cache: 'no-store', signal: ctl.signal });
                const text = res.ok ? await res.text() : '';
                clearTimeout(timer);
                return { ok: res.ok, status: res.status, text: text };
              } catch (e) {
                return { ok: false, status: 0, text: '' };
              }
            }

            function sourceUnavailable(status) {
              return status === 0 || status === 408 || status === 429 || status >= 500;
            }

            async function fetchText(url, abortBox) {
              const r = await fetchResult(url, 2500);
              return r.ok ? r.text : null;
            }

            async function fetchStatus() {
              const r = await fetchResult('/status-json.xsl', 2500);
              if (!r.ok) return null;
              try { return JSON.parse(r.text); } catch (e) { return null; }
            }

            function findSource(data, mount) {
              const raw = data && data.icestats ? data.icestats.source : null;
              const list = Array.isArray(raw) ? raw : (raw ? [raw] : []);
              const wanted = normMount(mount);
              for (const s of list) {
                if (!s) continue;
                let m = s.mount ? normMount(s.mount) : '';
                if (!m && s.listenurl) {
                  try { m = normMount(new URL(s.listenurl).pathname); } catch (e) {}
                }
                if (m === wanted) return s;
              }
              return null;
            }

            function listenerCount(src) {
              const num = (v) => {
                const n = Number(v);
                return isFinite(n) && n > 0 ? n : 0;
              };
              if (!src) return 0;
              return num(src.listeners) + num(src.hls_listeners) + num(src.dash_listeners);
            }

            /* ---------- HLS playlist parsing ---------- */
            function parseHls(text) {
              const lines = text.split(/\r?\n/);
              let mediaSeq = 0;
              let mapUri = null;
              let disc = false;
              let ended = false;
              const segs = [];
              let pendingDur = null;
              for (const raw of lines) {
                const line = raw.trim();
                if (!line) continue;
                if (line.startsWith('#EXT-X-MEDIA-SEQUENCE:')) {
                  mediaSeq = parseInt(line.split(':')[1], 10) || 0;
                } else if (line.startsWith('#EXT-X-MAP:')) {
                  const m = line.match(/URI="([^"]+)"/);
                  if (m) mapUri = m[1];
                } else if (line.startsWith('#EXT-X-DISCONTINUITY')) {
                  if (!line.startsWith('#EXT-X-DISCONTINUITY-SEQUENCE')) disc = true;
                } else if (line.startsWith('#EXT-X-ENDLIST')) {
                  ended = true;
                } else if (line.startsWith('#EXT-X-PROGRAM-DATE-TIME:')) {
                  continue;
                } else if (line.startsWith('#EXTINF:')) {
                  pendingDur = parseFloat(line.split(':')[1]) || 0;
                } else if (line.startsWith('#')) {
                  continue;
                } else {
                  segs.push({ uri: line, duration: pendingDur || 0, discontinuity: disc });
                  pendingDur = null;
                  disc = false;
                }
              }
              return {
                mapUri: mapUri,
                ended: ended,
                segments: segs.map((s, i) => ({ seq: mediaSeq + i, url: s.uri, duration: s.duration, discontinuity: s.discontinuity }))
              };
            }

            /* ---------- DASH manifest parsing ---------- */
            function parseDash(xmlText) {
              const doc = new DOMParser().parseFromString(xmlText, 'application/xml');
              if (!doc || doc.getElementsByTagName('parsererror').length) return null;
              const tmpl = doc.getElementsByTagName('SegmentTemplate')[0];
              if (!tmpl) return null;
              const timescale = parseInt(tmpl.getAttribute('timescale') || '1', 10) || 1;
              const initAttr = tmpl.getAttribute('initialization') || 'init.mp4';
              const mediaAttr = tmpl.getAttribute('media') || 'seg-$Number$.m4s';
              const startNumber = parseInt(tmpl.getAttribute('startNumber') || '1', 10) || 1;
              const nodes = Array.from(doc.getElementsByTagName('S'));
              const segments = [];
              let number = startNumber;
              for (const n of nodes) {
                const d = parseInt(n.getAttribute('d') || '0', 10) || 0;
                const r = parseInt(n.getAttribute('r') || '0', 10) || 0;
                const url = mediaAttr.replace(/\$Number\$/, String(number));
                segments.push({ seq: number, url: url, duration: d / timescale });
                number += 1 + r;
              }
              return { initUri: initAttr, segments: segments };
            }

            /* ---------- Codec-Erkennung fuer generisches MSE (fMP4/WebM) ---------- */
            function bytesToAscii(u8, start, end) {
              let s = '';
              const lim = Math.min(end, u8.length);
              for (let i = start; i < lim; i++) s += String.fromCharCode(u8[i]);
              return s;
            }

            function indexOfBytes(u8, pat, from) {
              const start = from || 0;
              for (let i = start; i + pat.length <= u8.length; i++) {
                let ok = true;
                for (let j = 0; j < pat.length; j++) if (u8[i + j] !== pat[j]) { ok = false; break; }
                if (ok) return i;
              }
              return -1;
            }

            function normalizeCodec(c) {
              if (!c) return c;
              const l = String(c).trim();
              if (l === 'Opus' || l === 'opus') return 'opus';
              if (l === 'fLaC' || l === 'flac') return 'flac';
              if (l === 'vorbis' || l === 'Vorbis') return 'vorbis';
              return l;
            }

            function mseTypeFromCodec(mime, codec) {
              if (mime === 'audio/mpeg') return 'audio/mpeg';
              if (!codec) return null;
              const c = normalizeCodec(codec);
              if (mime === 'audio/mp4') return 'audio/mp4; codecs="' + c + '"';
              if (mime === 'audio/webm') return 'audio/webm; codecs="' + c + '"';
              return null;
            }

            /* Liest den MSE-Codec-String aus einem Init-Segment (MP4/moov oder WebM/EBML). */
            function codecFromInitBytes(u8) {
              if (!u8 || u8.length < 8) return null;
              if (u8[0] === 0x1A && u8[1] === 0x45 && u8[2] === 0xDF && u8[3] === 0xA3) {
                const w = bytesToAscii(u8, 0, Math.min(u8.length, 4096));
                if (w.indexOf('A_VORBIS') !== -1) return 'audio/webm; codecs="vorbis"';
                if (w.indexOf('A_OPUS') !== -1) return 'audio/webm; codecs="opus"';
                return null;
              }
              const w = bytesToAscii(u8, 0, Math.min(u8.length, 4096));
              if (w.indexOf('Opus') !== -1) return 'audio/mp4; codecs="opus"';
              if (w.indexOf('fLaC') !== -1) return 'audio/mp4; codecs="flac"';
              if (w.indexOf('ipcm') !== -1) return 'audio/mp4; codecs="ipcm"';
              if (w.indexOf('fpcm') !== -1) return 'audio/mp4; codecs="fpcm"';
              const idx = indexOfBytes(u8, [0x65, 0x73, 0x64, 0x73]); /* 'esds' */
              if (idx >= 0) {
                let q = idx + 8; /* nach type(4)+fullbox(4) */
                const end = Math.min(u8.length, idx + 136);
                if (q < end && u8[q] === 0x03) {
                  q++;
                  while (q < end && (u8[q] & 0x80)) q++;
                  q++;
                  if (q + 3 <= end) {
                    q += 2; /* ES_ID */
                    const flags = u8[q++];
                    if (flags & 0x80) q += 2;
                    if (flags & 0x40) { if (q < end) { const ul = u8[q++]; q += ul; } }
                    if (flags & 0x20) q += 2;
                    if (q + 2 <= end && u8[q] === 0x04) {
                      q++;
                      while (q < end && (u8[q] & 0x80)) q++;
                      q++;
                      if (q < end) {
                        const oti = u8[q];
                        if (oti === 0x6B || oti === 0x69) {
                          return 'audio/mp4; codecs="mp4a.' + (oti === 0x69 ? '69' : '6B') + '"';
                        }
                        if (oti === 0x40) {
                          for (let r = q; r + 3 < end && r < q + 32; r++) {
                            if (u8[r] === 0x05) {
                              let k = r + 1;
                              while (k < end && (u8[k] & 0x80)) k++;
                              if (k >= end) break;
                              k++;
                              if (k + 2 <= end) {
                                let aot = u8[k] >> 3;
                                if (aot === 31) aot = 32 + (((u8[k] & 7) << 3) | (u8[k + 1] >> 5));
                                return 'audio/mp4; codecs="mp4a.40.' + aot + '"';
                              }
                              break;
                            }
                          }
                          return 'audio/mp4; codecs="mp4a.40.2"';
                        }
                      }
                    }
                  }
                }
              }
              return null;
            }

            /* Ermittelt den MSE-Typ aus DASH-Manifest (mimeType/codecs) oder HLS-Init-Segment. */
            async function detectMseType(mount, hlsText, dashText, ctype) {
              let mime = null;
              let codec = null;
              if (dashText) {
                const mm = dashText.match(/mimeType="([^"]+)"/);
                const cm = dashText.match(/codecs="([^"]+)"/);
                if (mm) mime = mm[1];
                if (cm) codec = cm[1];
                if (mime === 'audio/mpeg') return 'audio/mpeg';
                if (mime && codec) {
                  const t = mseTypeFromCodec(mime, codec);
                  if (t) return t;
                }
              }
              if (hlsText) {
                const h = parseHls(hlsText);
                if (h.mapUri) {
                  const base = mount.endsWith('/') ? mount : mount + '/';
                  const u = /^[a-z]+:\/\//i.test(h.mapUri) || h.mapUri.startsWith('/') ? h.mapUri : base + h.mapUri;
                  try {
                    const res = await fetch(absUrl(u), { cache: 'no-store' });
                    if (res.ok) {
                      const buf = new Uint8Array(await res.arrayBuffer());
                      const t = codecFromInitBytes(buf);
                      if (t) return t;
                    }
                  } catch (e) {}
                } else if (h.segments && h.segments.length && /\.mp3(\?|$)/i.test(h.segments[0].url)) {
                  return 'audio/mpeg';
                }
              }
              if (ctype === 'audio/mpeg') return 'audio/mpeg';
              if (mime === 'audio/mpeg') return 'audio/mpeg';
              return null;
            }

            /* ---------- Minimal MSE feeder for live HLS/DASH fMP4/WebM/ES ---------- */
            async function appendBuffer(sb, data, audio) {
              if (!audio.__mse || audio.__mse.closed) return;
              return new Promise((resolve) => {
                const onEnd = () => {
                  sb.removeEventListener('updateend', onEnd);
                  resolve();
                };
                sb.addEventListener('updateend', onEnd);
                try {
                  sb.appendBuffer(data);
                } catch (e) {
                  sb.removeEventListener('updateend', onEnd);
                  resolve();
                }
              });
            }

            function catchUpLive(audio) {
              try {
                const b = audio.buffered;
                if (!b || b.length === 0) return;
                const end = b.end(b.length - 1);
                const ahead = end - audio.currentTime;
                if (ahead > MSE_BUFFER_MAX_S) {
                  // Latenz nur kappen, wenn der Puffer ueber das Maximum
                  // hinauswaechst; Ziel ist ein stabiler ~10-s-Puffer.
                  audio.currentTime = Math.max(0, end - MSE_BUFFER_TARGET_S);
                }
              } catch (e) {}
            }

            function playOrShowReady(audio) {
              // Startet die Wiedergabe; wenn der Browser Autoplay blockiert
              // (z. B. Firefox nach Reconnect ohne neue Geste), bleibt der
              // Player bedienbar: Status zurueck auf Bereit, AutoResume merken.
              const onReject = () => {
                if (audio.__stopped || audio.__played) return;
                clearWatchdog(audio);
                audio.__autoResume = true;
                setState(audio, 'Bereit');
              };
              try {
                const p = audio.play();
                if (p && p.catch) p.catch(onReject);
                return p;
              } catch (e) {
                onReject();
                return null;
              }
            }

            function maybeStartMsePlayback(audio) {
              if (audio.__msePlayStarted || audio.__stopped) return;
              const buffered = audio.__mseBufferedS || 0;
              const waited = Date.now() - (audio.__mseWaitStart || Date.now());
              if (buffered < MSE_BUFFER_TARGET_S && waited < 25000) {
                if (audio.__started) {
                  setState(audio, 'Puffert (' + Math.floor(buffered) + ' s)...');
                }
                return;
              }
              // Zielpuffer erreicht (oder Sicherheits-Timeout, falls das
              // Segmentfenster kleiner als der Zielpuffer sein sollte).
              audio.__msePlayStarted = true;
              playOrShowReady(audio);
            }

            async function startMse(audio, sourceKind, firstText) {
              const mount = audio.getAttribute('data-mount');
              audio.__mseStarting = true;
              if (audio.__mseUrl) {
                try { URL.revokeObjectURL(audio.__mseUrl); } catch (e) {}
                audio.__mseUrl = null;
              }
              audio.__idleMse = null;
              const ms = new MediaSource();
              const objectUrl = URL.createObjectURL(ms);
              audio.__mseUrl = objectUrl;
              audio.__mse = ms;
              audio.__mseKind = sourceKind;
              audio.__mseSeen = new Set();
              audio.__mseInitDone = false;
              audio.__mseBufferedS = 0;
              audio.__msePlayStarted = false;
              audio.__mseWaitStart = Date.now();
              audio.__mseQueue = Promise.resolve();

              await new Promise((resolve) => {
                ms.addEventListener('sourceopen', resolve, { once: true });
                audio.src = objectUrl;
              });

              const mseType = audio.__mseType || XHE_CODEC;
              let sb;
              try {
                sb = ms.addSourceBuffer(mseType);
              } catch (e) {
                audio.__mseStarting = false;
                setDiag(audio, 'MSE SourceBuffer fuer ' + mseType + ' nicht moeglich: ' + e);
                stopPlayer(audio, 'MSE nicht verfuegbar');
                return;
              }
              audio.__mseSb = sb;
              audio.__mseInitPending = null;
              audio.__mseStarting = false;

              const schedule = (fn) => {
                audio.__mseQueue = audio.__mseQueue.then(fn).catch(() => {});
                return audio.__mseQueue;
              };

              const appendOne = (url, isInit, dur) => schedule(async () => {
                if (!audio.__mse || audio.__mse.closed || audio.__stopped) return;
                try {
                  const res = await fetch(absUrl(url), { cache: 'no-store' });
                  if (!res.ok) return;
                  const buf = await res.arrayBuffer();
                  if (!audio.__mse || audio.__mse.closed || audio.__stopped) return;
                  const sb2 = audio.__mseSb;
                  if (sb2.updating) {
                    await new Promise((resolve) => sb2.addEventListener('updateend', resolve, { once: true }));
                  }
                  await appendBuffer(sb2, buf, audio);
                  if (isInit) audio.__mseInitDone = true;
                  if (!isInit) {
                    audio.__mseBufferedS = (audio.__mseBufferedS || 0) + (Number(dur) || 0);
                  }
                  catchUpLive(audio);
                  if (!isInit) maybeStartMsePlayback(audio);
                } catch (e) {}
              });

              const ingest = (parsed, firstRun) => {
                if (!parsed) return;
                const base = mount.endsWith('/') ? mount : mount + '/';
                const resolve = (u) => {
                  if (!u) return u;
                  if (/^[a-z]+:\/\//i.test(u) || u.startsWith('/')) return u;
                  return base + u;
                };
                parsed = {
                  initUri: resolve(parsed.initUri),
                  segments: (parsed.segments || []).map((s) => ({
                    seq: s.seq,
                    url: resolve(s.url),
                    duration: s.duration
                  }))
                };
                if (!audio.__mseInitDone && audio.__mseInitPending === null) {
                  audio.__mseInitPending = parsed.initUri;
                  appendOne(parsed.initUri, true);
                }
                if (parsed.initUri && audio.__mseInitPending !== parsed.initUri) {
                  // Neues Init-Segment (Konfigurationswechsel): MSE neu aufsetzen
                  stopPlayer(audio, 'Konfigurationswechsel - bitte erneut starten');
                  return;
                }
                const segs = parsed.segments || [];
                const fresh = segs.filter((s) => !audio.__mseSeen.has(s.seq));
                // Beim ersten Mal die letzten ~10 s (Zielpuffer) laden statt
                // nur der letzten 3 Segmente.
                let toSend = fresh;
                if (firstRun && fresh.length) {
                  let acc = 0;
                  let startIdx = fresh.length;
                  for (let i = fresh.length - 1; i >= 0; i--) {
                    startIdx = i;
                    acc += (Number(fresh[i].duration) || 0);
                    if (acc >= MSE_BUFFER_TARGET_S) break;
                  }
                  toSend = fresh.slice(startIdx);
                }
                for (const s of toSend) {
                  audio.__mseSeen.add(s.seq);
                  appendOne(s.url, false, s.duration);
                }
              };

              const refresh = async (isFirst) => {
                if (!audio.__mse || audio.__stopped) return;
                const kind = audio.__mseKind;
                let parsed = null;
                if (kind === 'hls') {
                  const txt = isFirst ? firstText : await fetchText(mount + '/hls.m3u8');
                  if (txt) {
                    const h = parseHls(txt);
                    parsed = {
                      initUri: h.mapUri || (mount + '/init.mp4'),
                      segments: h.segments
                    };
                  }
                } else {
                  const txt = isFirst ? firstText : await fetchText(mount + '/manifest.mpd');
                  if (txt) {
                    const d = parseDash(txt);
                    if (d) parsed = d;
                  }
                }
                if (parsed) ingest(parsed, isFirst);
              };

              const first = sourceKind === 'hls' ? parseHls(firstText) : parseDash(firstText);
              if (first) {
                const parsed = sourceKind === 'hls'
                  ? { initUri: first.mapUri || (mount + '/init.mp4'), segments: first.segments }
                  : first;
                ingest(parsed, true);
              }

              audio.__mseTimer = setInterval(() => refresh(false), 2000);

              maybeStartMsePlayback(audio);
            }

            // Live-MP3 ueber MSE (audio/mpeg): der klassische Stream wird per
            // fetch gelesen und in einen SourceBuffer gehaengt. Chromium/Edge
            // spielt live laufende MP3-Streams nicht im <audio>-Element ab,
            // MSE mit audio/mpeg dagegen schon.
            async function startMseMp3(audio) {
              const mount = audio.getAttribute('data-mount');
              audio.__mseStarting = true;
              if (audio.__mseUrl) {
                try { URL.revokeObjectURL(audio.__mseUrl); } catch (e) {}
                audio.__mseUrl = null;
              }
              audio.__idleMse = null;
              const ms = new MediaSource();
              const objectUrl = URL.createObjectURL(ms);
              audio.__mseUrl = objectUrl;
              audio.__mse = ms;
              audio.__mseKind = 'mp3';
              audio.__mseQueue = Promise.resolve();

              await new Promise((resolve) => {
                ms.addEventListener('sourceopen', resolve, { once: true });
                audio.src = objectUrl;
              });

              let sb;
              try {
                sb = ms.addSourceBuffer(MP3_TYPE);
              } catch (e) {
                audio.__mseStarting = false;
                setDiag(audio, 'MSE SourceBuffer fuer ' + MP3_TYPE + ' nicht moeglich: ' + e);
                stopPlayer(audio, 'MSE nicht verfuegbar');
                return;
              }
              audio.__mseSb = sb;
              audio.__mseStarting = false;

              const ctl = new AbortController();
              audio.__mseAbort = ctl;
              const queue = [];
              let appending = false;

              const pump = async () => {
                if (appending) return;
                appending = true;
                while (queue.length) {
                  if (!audio.__mse || audio.__mse.closed || audio.__stopped) {
                    appending = false;
                    return;
                  }
                  const chunk = queue.shift();
                  if (sb.updating) {
                    await new Promise((resolve) => sb.addEventListener('updateend', resolve, { once: true }));
                  }
                  if (!audio.__mse || audio.__mse.closed || audio.__stopped) {
                    appending = false;
                    return;
                  }
                  try {
                    sb.appendBuffer(chunk);
                  } catch (e) {
                    break;
                  }
                  catchUpLive(audio);
                }
                appending = false;
              };

              (async () => {
                try {
                  const res = await fetch(absUrl(mount), { cache: 'no-store', signal: ctl.signal });
                  if (!res.ok || !res.body) {
                    setDiag(audio, (audio.__diagBase || '') + '\nMP3-Stream nicht erreichbar (HTTP ' + res.status + ')');
                    stopPlayer(audio, 'Auto-Stopp (Stream nicht erreichbar)');
                    return;
                  }
                  const reader = res.body.getReader();
                  audio.__mp3Reader = reader;
                  for (;;) {
                    const r = await reader.read();
                    if (r.done) break;
                    if (!audio.__mse || audio.__stopped) break;
                    queue.push(r.value);
                    pump();
                    if (queue.length > 20) {
                      await new Promise((resolve) => setTimeout(resolve, 50));
                    }
                  }
                } catch (e) {
                  // abgebrochen (Stopp/Offline/Recovery) - nichts zu tun
                }
              })();

              playOrShowReady(audio);
            }

            function modeLabel(audio, mode) {
              if (mode === 'native-hls') return 'nativ HLS.';
              if (mode === 'native-classic') return 'nativ progressiver Stream.';
              if (mode === 'mse') return 'JavaScript/MSE-Fallback (' + (audio.__hlsText ? 'HLS' : 'DASH') + ').';
              if (mode === 'mse-mp3') return 'JavaScript/MSE (MP3).';
              return 'keine';
            }

            function applyMode(audio, mode, autoPlay) {
              const mount = audio.getAttribute('data-mount');
              audio.__mode = mode;
              clearWatchdog(audio);
              clearMse(audio);
              if (mode === 'native-hls') {
                audio.src = absUrl(mount + '/hls.m3u8');
              } else if (mode === 'native-classic') {
                audio.src = absUrl(mount);
              } else if (mode === 'mse' || mode === 'mse-mp3') {
                const hadSrc = !!audio.getAttribute('src');
                audio.removeAttribute('src');
                if (hadSrc) audio.load();
              }
              if (!autoPlay && (mode === 'mse' || mode === 'mse-mp3')) {
                // Leere MediaSource bereitstellen, damit die nativen
                // Audio-Controls aktiv sind; der Play-Klick loest das
                // play-Event aus und armPlayer() startet dann den MSE-Feeder.
                try {
                  const idle = new MediaSource();
                  audio.__mseUrl = URL.createObjectURL(idle);
                  audio.__idleMse = idle;
                  audio.src = audio.__mseUrl;
                } catch (e) {}
              }
              setDiag(audio, (audio.__diagBase || '') + '\nWiedergabe: ' + modeLabel(audio, mode));
              if (autoPlay) {
                if (mode === 'mse') {
                  if (audio.__hlsText) startMse(audio, 'hls', audio.__hlsText);
                  else if (audio.__dashText) startMse(audio, 'dash', audio.__dashText);
                } else if (mode === 'mse-mp3') {
                  startMseMp3(audio);
                } else {
                  playOrShowReady(audio);
                }
                armWatchdog(audio);
              }
            }

            function attemptFallback(audio) {
              const queue = audio.__fallbackModes;
              if (!queue || queue.length === 0) return false;
              let next = null;
              while (queue.length) {
                const m = queue.shift();
                if (m !== audio.__mode) { next = m; break; }
              }
              if (!next) return false;
              audio.__intentionalStop = true;
              clearMse(audio);
              clearWatchdog(audio);
              try { audio.pause(); audio.removeAttribute('src'); audio.load(); } catch (e) {}
              audio.__stopped = false;
              audio.__started = true;
              audio.__played = false;
              audio.__stopReason = null;
              audio.__intentionalStop = false;
              setState(audio, 'Startet (Fallback)...');
              applyMode(audio, next, true);
              return true;
            }

            // Neustart/Reconnect: bricht einen laufenden oder haengenden
            // fMP4-Player ab und prueft die Quelle neu (inkl. Auto-Resume,
            // falls die Quelle kurz fehlt). Max. 6 Versuche pro Minute.
            function recoverMp4Player(audio, label) {
              const now = Date.now();
              if (!audio.__recoverWindow || now - audio.__recoverWindow > 60000) {
                audio.__recoverWindow = now;
                audio.__recoverCount = 0;
              }
              audio.__recoverCount = (audio.__recoverCount || 0) + 1;
              if (audio.__recoverCount > 6) {
                setDiag(
                  audio,
                  (label || 'Stream unterbrochen') +
                  '\nWiedergabe startet nicht neu; bitte Play erneut druecken.'
                );
                audio.__started = false;
                stopPlayer(audio, 'Auto-Stopp (keine Wiedergabe)');
                return false;
              }
              audio.__intentionalStop = true;
              clearMse(audio);
              clearWatchdog(audio);
              try { audio.pause(); audio.removeAttribute('src'); audio.load(); } catch (e) {}
              audio.__stopped = false;
              audio.__offline = false;
              audio.__retryable = false;
              audio.__mp4Unsupported = false;
              audio.__played = false;
              audio.__progTime = undefined;
              audio.__progAt = 0;
              audio.__started = true;
              audio.__autoResume = true;
              audio.__wantPlay = true;
              setState(audio, 'Verbinde neu...');
              setDiag(audio, (label || 'Stream unterbrochen') + ' - pruefe Quelle ...');
              if (!audio.__configuring) configureMp4Player(audio);
              return true;
            }

            function initReadyOf(src) {
              return !!src && (src.mp4_ready === true || src.mp4_ready === '1' ||
                               src.mp4_ready === 1 || src.mp4_ready === 'true');
            }

            function classicReadyOf(src, ctype) {
              if (!src) return false;
              if (initReadyOf(src)) return true;
              // Klassisches WebM (format_webm_dash) setzt mp4_ready nur fuer
              // HLS/DASH-Inits; der klassische WebM-Stream ist ohne
              // Init-Segment sofort nutzbar.
              return (ctype || '').trim().toLowerCase() === 'audio/webm';
            }

            function protoListOf(src) {
              if (!src || src.mp4_protocols == null) return null;
              const list = String(src.mp4_protocols).split(',')
                .map((s) => s.trim()).filter((s) => s.length > 0);
              return list.length ? list : null;
            }

            async function configureMp4Player(audio) {
              if (audio.__configuring) return;
              audio.__configuring = true;
              audio.__intentionalStop = true;
              audio.__played = false;
              const mount = audio.getAttribute('data-mount');
              const ctype = (audio.getAttribute('data-ctype') || '').trim().toLowerCase();
              const isMp3 = ctype === MP3_TYPE;
              const isMp4 = ctype.indexOf('mp4') !== -1;
              const mseMp3 = mseMp3Supported();
              let genericMseType = null;
              let genericMseOk = false;
              audio.__configured = false;
              audio.__mp4Unsupported = false;
              audio.__retryable = false;
              audio.__offline = false;
              // Eigene Quellenverwaltung: <source>-Kinder entfernen, damit
              // audio.load() keinen Live-Stream im Hintergrund laedt.
              audio.querySelectorAll('source').forEach((el) => el.remove());
              audio.removeAttribute('src');
              audio.load();
              const nativeHls = HLS_TYPES.some((t) => {
                try { return audio.canPlayType(t) !== ''; } catch (e) { return false; }
              });
              let nativeCodec = '';
              try { nativeCodec = audio.canPlayType(XHE_CODEC); } catch (e) {}
              let mseOk = false;
              try {
                mseOk = !!(window.MediaSource && MediaSource.isTypeSupported(XHE_CODEC));
              } catch (e) {}

              // Decoder-Erkennung je Browser/Plattform: canPlayType und MSE sind
              // nicht ueberall aussagekraeftig (z. B. Chrome/Opera auf Android).
              let capNative = false;
              let capMse = false;
              let capText = 'n/a';
              if (navigator.mediaCapabilities && typeof navigator.mediaCapabilities.decodingInfo === 'function') {
                try {
                  const c = await navigator.mediaCapabilities.decodingInfo({
                    type: 'file',
                    audio: { contentType: XHE_CODEC, channels: '2', bitrate: 24000, samplerate: 48000 }
                  });
                  capNative = !!(c && c.supported);
                } catch (e) {}
                try {
                  const c = await navigator.mediaCapabilities.decodingInfo({
                    type: 'media-source',
                    audio: { contentType: XHE_CODEC, channels: '2', bitrate: 24000, samplerate: 48000 }
                  });
                  capMse = !!(c && c.supported);
                } catch (e) {}
                capText = (capNative ? 'file=ja' : 'file=nein') +
                          ', media-source=' + (capMse ? 'ja' : 'nein');
              }
              const canNativeCodec = nativeCodec !== '' || capNative;
              const canMse = mseOk || capMse;

              // Quelle kann beim Neustart kurz fehlen oder noch kein Init
              // haben (503/500). Ruhig erneut pruefen, statt den Player als
              // "nicht unterstuetzt" zu markieren. Klassisch wird ueber die
              // Protokoll-/Ready-Stats geprueft, damit kein Probe-Listener
              // erzeugt und der Zaehler nicht verfaelscht wird.
              let src = null;
              let proto = null;
              let hlsRes = { ok: false, status: 0, text: '' };
              let dashRes = { ok: false, status: 0, text: '' };
              let hlsReady = false;
              let hlsNativeReady = false;
              let dashReady = false;
              let transient = true;
              for (let attempt = 0; attempt < 15; attempt++) {
                const st = await fetchStatus();
                src = findSource(st, mount);
                proto = null;
                hlsRes = { ok: false, status: 0, text: '' };
                dashRes = { ok: false, status: 0, text: '' };
                hlsReady = false;
                hlsNativeReady = false;
                dashReady = false;
                genericMseType = null;
                genericMseOk = false;
                transient = true;
                let ready = false;

                if (src) {
                  proto = protoListOf(src);
                  // Quellen ohne Protokoll-Stats (z. B. klassisches WebM ueber
                  // format_ebml oder fremde Icecast-Mounts) sind klassisch.
                  if (!proto) proto = ['classic'];
                  if (proto) {
                    const hlsEnabled = proto.indexOf('hls') !== -1;
                    const dashEnabled = proto.indexOf('dash') !== -1;
                    const classicEnabled = proto.indexOf('classic') !== -1;
                    if (hlsEnabled) {
                      hlsRes = await fetchResult(mount + '/hls.m3u8', 2500);
                      if (hlsRes.ok) {
                        const p = parseHls(hlsRes.text);
                        hlsReady = !!(p && p.segments && p.segments.length >= 1);
                        // Natives HLS braucht eine ausreichend gefuellte
                        // Live-Playlist (mind. 3 Segmente); mit nur einem
                        // Segment bricht der native Player nach dem Start ab.
                        hlsNativeReady = hlsReady && p.segments.length >= 3;
                      }
                    }
                    if (dashEnabled) {
                      dashRes = await fetchResult(mount + '/manifest.mpd', 2500);
                      if (dashRes.ok) {
                        const p = parseDash(dashRes.text);
                        dashReady = !!(p && p.segments && p.segments.length > 0);
                      }
                    }
                    const hlsTextNow = hlsRes.ok ? hlsRes.text : null;
                    const dashTextNow = dashRes.ok ? dashRes.text : null;
                    if (hlsTextNow || dashTextNow) {
                      try {
                        genericMseType = await detectMseType(mount, hlsTextNow, dashTextNow, ctype);
                      } catch (e) { genericMseType = null; }
                      try {
                        genericMseOk = !!(genericMseType && window.MediaSource &&
                                          MediaSource.isTypeSupported(genericMseType));
                      } catch (e) { genericMseOk = false; }
                    }
                    // Bereit, sobald klassisch (inkl. Init-ready) und alle
                    // aktivierten HLS-/DASH-Manifeste nutzbar sind; ohne
                    // Classic genuegt ein nutzbares HLS-/DASH-Manifest.
                    const classicReady = classicEnabled && classicReadyOf(src, ctype);
                    const hlsOkNow = !hlsEnabled || hlsReady;
                    const dashOkNow = !dashEnabled || dashReady;
                    if (classicReady) ready = hlsOkNow && dashOkNow;
                    else ready = hlsOkNow && dashOkNow && (hlsReady || dashReady);
                    if (ready) {
                      transient = false;
                    } else if ((hlsEnabled && sourceUnavailable(hlsRes.status)) ||
                               (dashEnabled && sourceUnavailable(dashRes.status))) {
                      transient = true;
                    } else if ((hlsEnabled && hlsRes.ok && !hlsReady) ||
                               (dashEnabled && dashRes.ok && !dashReady)) {
                      transient = true;
                    } else if (classicEnabled && !classicReadyOf(src, ctype) && !hlsReady && !dashReady) {
                      transient = true;
                    } else {
                      transient = false;
                    }
                  }
                }
                if (ready || audio.__stopped) break;
                if (!transient || attempt >= 14) break;
                if (audio.__wantPlay || audio.__started || audio.__autoResume) {
                  setState(audio, 'Stream startet...');
                }
                setDiag(audio, src
                  ? 'Stream ist noch nicht bereit. Warte auf die Quelle ...'
                  : 'Der Stream ist gerade offline. Sobald BUTT wieder sendet, verbindet der Player automatisch.');
                await new Promise((r) => setTimeout(r, 2000));
                if (audio.__stopped) break;
              }
              if (audio.__stopped) {
                audio.__configuring = false;
                audio.__configured = true;
                return;
              }

              const hlsText = hlsRes.ok ? hlsRes.text : null;
              const dashText = dashRes.ok ? dashRes.text : null;
              const protos = proto || [];
              const hlsEnabled = protos.indexOf('hls') !== -1;
              const dashEnabled = protos.indexOf('dash') !== -1;
              const classicEnabled = protos.indexOf('classic') !== -1;
              const initReady = classicReadyOf(src, ctype);
              const classicOk = classicEnabled && (initReady || hlsReady || dashReady);

              const diag = [
                'Nativ HLS: ' + (nativeHls ? 'ja' : 'nein') +
                  ' | Nativ ' + XHE_CODEC + ': "' + nativeCodec + '"' +
                  ' | MSE xHE: ' + (mseOk ? 'ja' : 'nein') +
                  ' | MSE MP3: ' + (mseMp3 ? 'ja' : 'nein') +
                  ' | MSE-Typ: ' + (genericMseType
                    ? (genericMseType + (genericMseOk ? '' : ' (nicht unterstuetzt)'))
                    : 'n/a') +
                  ' | MediaCapabilities: ' + capText,
                'Quellen: ' + (proto ? (
                  'klassisch ' + (classicEnabled ? (classicOk ? 'OK' : 'wartet') : 'aus') +
                  ', HLS ' + (hlsEnabled
                    ? (hlsReady ? 'OK' : (hlsRes.ok ? 'wartet' : 'nein (' + hlsRes.status + ')'))
                    : 'aus') +
                  ', DASH ' + (dashEnabled
                    ? (dashReady ? 'OK' : (dashRes.ok ? 'wartet' : 'nein (' + dashRes.status + ')'))
                    : 'aus')
                ) : 'wartet')
              ];

              const chain = [];
              const mseCandidate = !!(genericMseOk && (hlsReady || dashReady));
              // Chromium (Edge/Chrome) begrenzt den Lesepuffer nativer Live-
              // <audio>-Streams auf ~2-3 s; MSE erlaubt den 10-s-Zielpuffer.
              const isChromium = /Chrom(e|ium)|Edg\//i.test(navigator.userAgent || '');
              if (isMp3) {
                // MP3 (audio/mpeg): Chromium/Edge spielt live laufende MP3-
                // Streams nicht im <audio>-Element; dort MSE mit audio/mpeg.
                // Firefox/Safari spielen den klassischen Stream nativ.
                if (classicEnabled && mseMp3) chain.push('mse-mp3');
                else if (classicOk) chain.push('native-classic');
                if (nativeHls && hlsNativeReady) chain.push('native-hls');
                if (mseCandidate) chain.push('mse');
              } else if (isChromium && mseCandidate) {
                chain.push('mse');
                if (classicOk) chain.push('native-classic');
                if (nativeHls && hlsNativeReady) chain.push('native-hls');
              } else {
                // Firefox/Safari: natives progressives Format zuerst (erbt den
                // Server-Burst als Puffer), danach natives HLS, zuletzt MSE.
                if (classicOk) chain.push('native-classic');
                if (nativeHls && hlsNativeReady) chain.push('native-hls');
                if (mseCandidate) chain.push('mse');
              }

              audio.__hlsText = hlsText;
              audio.__dashText = dashText;
              audio.__mseType = genericMseType || null;
              audio.__fallbackModes = chain.slice();
              audio.__diagBase = diag.join('\n');

              if (chain.length) {
                audio.__offline = false;
                audio.__retryable = false;
                audio.__mp4Unsupported = false;
                audio.__autoResume = false;
                // Waehrend __configuring sind abort/error-Events des alten
                // load() ignoriert; mode/src werden vor dem Play gesetzt.
                applyMode(audio, chain[0], false);
              } else {
                audio.__mode = null;
                const anySource = !!(hlsText || dashText || classicOk);
                if (transient || !src) {
                  const sourceAbsent = !src;
                  audio.__offline = sourceAbsent;
                  audio.__retryable = true;
                  audio.__mp4Unsupported = false;
                  audio.__autoResume = audio.__autoResume || audio.__wantPlay || audio.__started;
                  audio.__diagBase = sourceAbsent
                    ? 'Der Stream ist gerade offline. Sobald BUTT wieder sendet, verbindet der Player automatisch.'
                    : 'Stream ist noch nicht bereit. Warte auf die Quelle ...';
                  setDiag(audio, audio.__diagBase);
                  setState(audio, sourceAbsent ? 'Stream offline' : 'Stream startet...');
                  const card = audio.closest('.box');
                  if (card) {
                    if (sourceAbsent) card.classList.add('offline');
                    else card.classList.remove('offline');
                  }
                } else if (!anySource) {
                  audio.__mp4Unsupported = true;
                  audio.__offline = false;
                  audio.__retryable = false;
                  diag.push('Fuer diesen Mount sind HLS/DASH/progressives fMP4 nicht aktiv (Protokolle pruefen).');
                  audio.__diagBase = diag.join('\n');
                  setDiag(audio, audio.__diagBase);
                  setState(audio, 'Nicht unterstuetzt');
                } else {
                  audio.__mp4Unsupported = true;
                  audio.__offline = false;
                  audio.__retryable = false;
                  if (isMp3) {
                    diag.push('Fuer diesen MP3-Mount ist kein Wiedergabeweg verfuegbar ' +
                              '(klassischen Stream aktivieren oder HLS/DASH im Browser pruefen).');
                  } else if (isMp4) {
                    diag.push('Kein Wiedergabeweg fuer diesen fMP4-Mount in diesem Browser erkannt. ' +
                              'Nativ progressives fMP4 und HLS werden direkt versucht; ' +
                              'JavaScript/MSE wird mit dem erkannten Codec (z. B. mp4a.40.2/5/42, Opus, FLAC) genutzt. ' +
                              'Sonst Safari oder einen passenden Player nutzen; direkte Links siehe unten.');
                  } else {
                    diag.push('Kein Wiedergabeweg fuer diesen Mount in diesem Browser erkannt ' +
                              '(Browser-Decoder und aktive Protokolle pruefen); direkte Links siehe unten.');
                  }
                  audio.__diagBase = diag.join('\n');
                  setDiag(audio, audio.__diagBase);
                  setState(audio, 'Nicht unterstuetzt');
                }
              }

              audio.__configuring = false;
              audio.__configured = true;
              audio.__intentionalStop = false;
              if (chain.length) {
                const want = audio.__wantPlay;
                audio.__wantPlay = false;
                if (want) {
                  audio.__started = true;
                  audio.__intentionalStop = false;
                  if (audio.__mode === 'mse') {
                    setState(audio, 'Startet (MSE)...');
                    if (audio.__hlsText) startMse(audio, 'hls', audio.__hlsText);
                    else if (audio.__dashText) startMse(audio, 'dash', audio.__dashText);
                    armWatchdog(audio);
                  } else if (audio.__mode === 'mse-mp3') {
                    setState(audio, 'Startet (MSE)...');
                    startMseMp3(audio);
                    armWatchdog(audio);
                  } else {
                    setState(audio, 'Startet...');
                    playOrShowReady(audio);
                    armWatchdog(audio);
                  }
                } else {
                  setState(audio, 'Bereit');
                }
              } else if (!transient && src) {
                if (audio.__mp4Unsupported) {
                  audio.__autoResume = audio.__autoResume || audio.__wantPlay || audio.__started;
                }
                audio.__wantPlay = false;
              }
            }

            function armPlayer(audio) {
              const ctype = (audio.getAttribute('data-ctype') || '').trim();
              const managed = isManagedType(ctype);
              const mount = audio.getAttribute('data-mount');
              if (managed && !audio.__configured) return;
              if (audio.__mode === 'mse') {
                if (audio.__mse || audio.__mseStarting) return;
                if (audio.__idleMse) clearMse(audio);
                if (audio.__hlsText) {
                  startMse(audio, 'hls', audio.__hlsText);
                } else if (audio.__dashText) {
                  startMse(audio, 'dash', audio.__dashText);
                }
                return;
              }
              if (audio.__mode === 'mse-mp3') {
                if (audio.__mse || audio.__mseStarting) return;
                if (audio.__idleMse) clearMse(audio);
                startMseMp3(audio);
                return;
              }
              if (audio.__mode === 'native-hls') {
                const hlsUrl = absUrl(mount + '/hls.m3u8');
                if (audio.src !== hlsUrl) audio.src = hlsUrl;
                return;
              }
              if (audio.__mode === 'native-classic') {
                if (!audio.getAttribute('src')) audio.src = absUrl(mount);
                return;
              }
              if (audio.__mp4Unsupported) return;
              if (mount && !audio.getAttribute('src')) {
                audio.setAttribute('src', mount);
              }
            }

            function armWatchdog(audio) {
              clearWatchdog(audio);
              audio.__startTimer = setTimeout(() => {
                audio.__startTimer = null;
                if (audio.__stopped || audio.paused || audio.__played) return;
                if (audio.__mode !== 'mse' && audio.__mode !== 'mse-mp3' &&
                    audio.__fallbackModes && audio.__fallbackModes.length) {
                  if (attemptFallback(audio)) return;
                }
                setDiag(
                  audio,
                  (audio.__diagBase || '') +
                  '\nWiedergabe startet nicht (Format evtl. nicht unterstuetzt). ' +
                  'Auto-Stopp; bitte Browser/Decoder pruefen.'
                );
                stopPlayer(audio, 'Auto-Stopp (keine Wiedergabe)');
              }, (audio.__mode === 'mse' || audio.__mode === 'mse-mp3') ? 15000 : 8000);
            }

            players.forEach((audio) => {
              const ctype = (audio.getAttribute('data-ctype') || '').trim();
              const managed = isManagedType(ctype);

              if (ctype && typeof audio.canPlayType === 'function') {
                setDiag(audio, 'Native canPlayType("' + ctype + '"): "' + audio.canPlayType(ctype) + '"');
              }

              if (managed) {
                configureMp4Player(audio);
              }

              audio.addEventListener('play', () => {
                if (audio.__configuring) {
                  if (managed) {
                    audio.__wantPlay = true;
                    audio.__started = true;
                    setState(audio, 'Pruefe Codec...');
                  }
                  return;
                }
                audio.__intentionalStop = false;
                audio.__stopped = false;
                audio.__stopReason = null;
                audio.__played = false;
                if (managed && !audio.__configured) {
                  audio.__wantPlay = true;
                  audio.__started = true;
                  setState(audio, 'Pruefe Codec...');
                  if (!audio.__configuring) configureMp4Player(audio);
                  return;
                }
                if (managed && audio.__retryable) {
                  audio.__autoResume = true;
                  audio.__started = true;
                  audio.__wantPlay = true;
                  setState(audio, audio.__offline ? 'Stream offline' : 'Stream startet...');
                  try { audio.pause(); } catch (e) {}
                  if (!audio.__configuring) configureMp4Player(audio);
                  return;
                }
                if (managed && audio.__offline) {
                  audio.__autoResume = true;
                  audio.__started = true;
                  audio.__wantPlay = true;
                  setState(audio, 'Stream offline');
                  try { audio.pause(); } catch (e) {}
                  return;
                }
                if (managed && audio.__mp4Unsupported) {
                  audio.__started = false;
                  setState(audio, 'Nicht unterstuetzt');
                  try { audio.pause(); } catch (e) {}
                  return;
                }
                audio.__started = true;
                armPlayer(audio);
                // Mehrere Streams duerfen gleichzeitig laufen: der Start eines
                // Players stoppt die anderen nicht mehr.
                if (audio.__mode === 'mse' || audio.__mode === 'mse-mp3') {
                  setState(audio, 'Startet (MSE)...');
                } else {
                  setState(audio, 'Startet...');
                }
                armWatchdog(audio);
              });

              audio.addEventListener('playing', () => {
                if (audio.__configuring) return;
                audio.__played = true;
                audio.__progTime = audio.currentTime;
                audio.__progAt = Date.now();
                clearWatchdog(audio);
                setState(audio, 'Laeuft');
              });

              audio.addEventListener('pause', () => {
                if (audio.__configuring || audio.__intentionalStop) return;
                if (!audio.ended) audio.__autoResume = false;
              });

              audio.addEventListener('ended', () => {
                if (audio.__configuring || audio.__intentionalStop) return;
                if (managed && audio.__played && !audio.__offline) {
                  recoverMp4Player(audio, 'Stream unterbrochen');
                  return;
                }
                stopPlayer(audio, 'Auto-Stopp (ended)');
              });

              // Nur echte Fehler des aktuellen Ladevorgangs behandeln.
              // abort/stalled sind nicht fatal (Watchdog und pollMounts
              // uebernehmen) und ein error ohne audio.error stammt von einem
              // veralteten load()/removeAttribute() (z. B. beim Neustart).
              audio.addEventListener('error', () => {
                if (audio.__configuring || audio.__intentionalStop) return;
                if (!audio.error) return;
                if (audio.__offline) {
                  stopPlayer(audio, 'Stream offline');
                  return;
                }
                if (!audio.__played && managed &&
                    (audio.__mode === 'native-hls' || audio.__mode === 'native-classic') &&
                    audio.__fallbackModes && audio.__fallbackModes.length) {
                  if (attemptFallback(audio)) return;
                }
                if (audio.__played && managed) {
                  // Laufende Wiedergabe abgebrochen (z. B. Neustart nach
                  // Einstellungsaenderung): Quelle neu pruefen und fortsetzen.
                  recoverMp4Player(audio, 'Stream unterbrochen');
                  return;
                }
                if (!audio.__played && managed) {
                  setDiag(
                    audio,
                    (audio.__diagBase || '') +
                    '\nWiedergabe fehlgeschlagen. ' +
                    ((audio.__mode === 'mse' || audio.__mode === 'mse-mp3')
                      ? 'MSE-Fallback konnte nicht starten.'
                      : 'Native Wiedergabe nicht moeglich; bitte Browser/Decoder pruefen.')
                  );
                }
                stopPlayer(audio, 'Auto-Stopp (error)');
              });
            });

            async function pollMounts() {
              try {
                const data = await fetchStatus();
                if (!data) return;
                const raw = data && data.icestats ? data.icestats.source : null;
                const list = Array.isArray(raw) ? raw : (raw ? [raw] : []);
                const byMount = new Map();

                for (const s of list) {
                  if (!s) continue;
                  let m = s.mount ? normMount(s.mount) : '';
                  if (!m && s.listenurl) {
                    try { m = normMount(new URL(s.listenurl).pathname); } catch (e) {}
                  }
                  if (m) byMount.set(m, s);
                }

                players.forEach((audio) => {
                  const m = normMount(audio.getAttribute('data-mount'));
                  const card = audio.closest('.box');
                  const src = byMount.get(m);
                  const listenersEl = card ? card.querySelector('[data-role="listeners"]') : null;
                  const managed = isManagedType(audio.getAttribute('data-ctype') || '');

                  if (listenersEl) {
                    listenersEl.textContent = String(listenerCount(src));
                  }

                  if (!src) {
                    if (!audio.__offline) {
                      const want = audio.__autoResume || audio.__started || audio.__played ||
                                   (managed && audio.__wantPlay);
                      if (want) audio.__autoResume = true;
                      if (!audio.__stopped) stopPlayer(audio, 'Stream offline');
                      audio.__offline = true;
                      audio.__retryable = false;
                      audio.__mp4Unsupported = false;
                    }
                    setState(audio, 'Stream offline');
                    setDiag(audio, 'Der Stream ist gerade offline. Sobald BUTT wieder sendet, verbindet der Player automatisch.');
                    if (card) card.classList.add('offline');
                    return;
                  }

                  if (card) card.classList.remove('offline');

                  if (audio.__offline) {
                    const resume = audio.__autoResume || audio.__wantPlay || audio.__started;
                    audio.__intentionalStop = false;
                    audio.__stopped = false;
                    audio.__stopReason = null;
                    audio.__configured = false;
                    audio.__mp4Unsupported = false;
                    audio.__offline = false;
                    audio.__retryable = false;
                    audio.__autoResume = false;
                    if (managed) {
                      audio.__wantPlay = resume;
                      if (resume) {
                        setState(audio, 'Stream wieder da, verbinde...');
                        setDiag(audio, 'Quelle ist wieder verfuegbar. Verbinde ...');
                      } else {
                        setState(audio, 'Bereit');
                        setDiag(audio, '');
                      }
                      if (!audio.__configuring) configureMp4Player(audio);
                    } else {
                      audio.__wantPlay = false;
                      setState(audio, 'Bereit');
                      setDiag(audio, '');
                      if (resume) {
                        setState(audio, 'Startet...');
                        playOrShowReady(audio);
                      }
                    }
                    return;
                  }

                  // Stall-Erkennung: laeuft der Player, aber currentTime steht
                  // laenger als 6 s (z. B. nach schnellem Quell-Neustart, den
                  // pollMounts nicht als Offline gesehen hat), neu verbinden.
                  if (managed && audio.__played && audio.__started && !audio.__stopped &&
                      !audio.__configuring && !audio.__mp4Unsupported &&
                      !audio.paused) {
                    const tNow = audio.currentTime;
                    const nowMs = Date.now();
                    if (audio.__progTime === undefined ||
                        Math.abs(tNow - audio.__progTime) > 0.05) {
                      audio.__progTime = tNow;
                      audio.__progAt = nowMs;
                    } else if (audio.__progAt && nowMs - audio.__progAt > 6000) {
                      recoverMp4Player(audio, 'Stream haengt');
                      return;
                    }
                  }

                  if (managed && audio.__retryable && !audio.__configuring &&
                      !audio.__mp4Unsupported) {
                    configureMp4Player(audio);
                  }
                });
              } catch (e) {}
            }

            pollMounts();
            setInterval(pollMounts, 3000);
          })();
]]></script>
    </xsl:template>
</xsl:stylesheet>

