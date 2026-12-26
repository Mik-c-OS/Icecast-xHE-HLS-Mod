<xsl:stylesheet xmlns:xsl="http://www.w3.org/1999/XSL/Transform" version="1.0">
    <xsl:template name="player">
        <xsl:if test="not(allow-direct-access) or allow-direct-access = 'true'">
            <div>
                <ul class="playlists">
                    <li><a href="{@mount}">Direct</a></li>
                    <li><a href="{@mount}.m3u">M3U</a></li>
                    <li><a href="{@mount}.xspf">XSPF</a></li>
                    <xsl:if test="contains(mp4_protocols, 'hls')">
                        <li><a href="{concat(@mount, '/hls.m3u8')}">HLS</a></li>
                    </xsl:if>
                    <xsl:if test="contains(mp4_protocols, 'dash')">
                        <li><a href="{concat(@mount, '/manifest.mpd')}">DASH</a></li>
                    </xsl:if>
                </ul>

                <!-- Playlists section -->
                <h4>Play stream</h4>

                    <!-- Player: native Ogg/WebM/MP3/MP4 plus HLS/CMAF/xHE web player hook -->
                <xsl:if test="content-type and ((content-type = 'application/ogg') or (content-type = 'audio/ogg') or (content-type = 'audio/webm') or (content-type = 'audio/mp4') or (content-type = 'audio/mpeg') or (content-type = 'audio/aac') or (content-type = 'audio/x-aac') or (content-type = 'audio/wav') or (content-type = 'audio/x-wav') or (content-type = 'audio/wave') or (content-type = 'audio/vnd.wave') or contains(mp4_protocols, 'hls') or contains(mp4_protocols, 'dash'))">
                    <div class="audioplayer">
                        <audio controls="controls" preload="none"
                               data-mount="{@mount}"
                               data-ctype="{content-type}"
                               data-hls="{concat(@mount, '/hls.m3u8')}"
                               data-dash="{concat(@mount, '/manifest.mpd')}"
                               data-init="{concat(@mount, '/init.mp4')}">
                            <xsl:attribute name="src"><xsl:value-of select="@mount"/></xsl:attribute>
                        </audio>
                    </div>
                    <details class="stream-diag-details" hidden="hidden">
                        <summary>Stream status</summary>
                        <div class="stream-diag" data-role="diag"></div>
                    </details>
                </xsl:if>
            </div>
        </xsl:if>
    </xsl:template>
</xsl:stylesheet>
