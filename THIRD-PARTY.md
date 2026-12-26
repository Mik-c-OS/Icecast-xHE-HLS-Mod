# THIRD-PARTY – Icecast xHE/HLS Mod

General notice on the third-party components of this project. The complete
license texts are included unchanged, flat, next to the binaries in `bin\`;
the mapping is shown in the “License text in `bin\`” column.

| Component | Version | License | Location / license text in `bin\` |
|---|---|---|---|
| Icecast (base) | 2.5.0 | GPL-2.0 | `src\` (original tree), `COPYING`, `bin\icecast.COPYING` |
| Icecast xHE/HLS Mod (changes, web player/status page) | 2026-12-26 | GPL-2.0 | `src\`, `bin\icecast.exe`, `bin\web\`, `bin\admin\` |
| brotli (`libbrotlicommon.dll`, `libbrotlidec.dll`) | 1.2.1-2 | MIT | `brotli.LICENSE` |
| OpenSSL (`libcrypto-4-x64.dll`, `libssl-4-x64.dll`) | 4.1.1-2 | Apache-2.0 | `openssl.LICENSE` |
| curl (`libcurl-4.dll`) | 8.24.0-1 | curl (MIT/X-style) | `curl.COPYING` |
| gettext-runtime (`libintl-8.dll`) | 1.0-1 | LGPL-2.1-or-later | `gettext-runtime.COPYING`, `gettext-runtime.intl.COPYING.LIB`, `gettext-runtime.libasprintf.*` |
| libiconv (`libiconv-2.dll`) | 1.19.1-1 | LGPL-2.1-or-later | `libiconv.COPYING`, `libiconv.COPYING.LIB`, `libiconv.libcharset.COPYING.LIB` |
| libidn2 (`libidn2-0.dll`) | 2.3.8-5 | LGPL-3.0-or-later | `libidn2.COPYING`, `libidn2.COPYING.LESSERv3` |
| libunistring (`libunistring-5.dll`) | 1.5-1 | LGPL-3.0-or-later / GPL-2.0-or-later | `libunistring.LICENSE`, `libunistring.LICENSE.LIB` |
| nghttp2 (`libnghttp2-14.dll`) | 1.71.0-1 | MIT | `nghttp2.COPYING` |
| nghttp3 (`libnghttp3-9.dll`) | 1.19.0-1 | MIT | `nghttp3.COPYING` |
| ngtcp2 (`libngtcp2-16.dll`, `libngtcp2_crypto_ossl-0.dll`) | 1.26.0-3 | MIT | `ngtcp2.COPYING` |
| libogg (`libogg-0.dll`) | 1.3.6-1 | BSD-3-Clause | `libogg.COPYING` |
| libpsl (`libpsl-5.dll`) | 0.23.3-1 | MIT | `libpsl.COPYING` |
| librhash (`librhash.dll`) | 1.4.6-1 | MIT | `rhash.LICENSE` |
| libssh2 (`libssh2-1.dll`) | 1.11.1-4 | BSD-3-Clause | `libssh2.COPYING` |
| libvorbis (`libvorbis-0.dll`) | 1.3.7-3 | BSD-3-Clause | `libvorbis.COPYING` |
| libwinpthread (`libwinpthread-1.dll`) | 14.0.0 | MIT | `libwinpthread.COPYING` |
| libxml2 (`libxml2-16.dll`) | 2.15.4-3 | MIT | `libxml2.COPYING` |
| libxslt (`libxslt-1.dll`) | 1.1.45-2 | MIT | `libxslt.LICENSE` |
| zlib (`libz-1.dll`, `zlib1.dll`) | 1.4-3 | zlib | `zlib.LICENSE` |
| zstd (`libzstd.dll`) | 1.6.0-1 | BSD-3-Clause / GPL-2.0 | `zstd.LICENSE` |

The web player/status page is based on the Icecast web files (GPL-2.0) and
contains own JavaScript extensions; the complete source is in `src\web\`,
the shipped files are in `bin\web\`.
