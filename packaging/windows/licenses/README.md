# Licence texts added for rc2

These are the upstream texts for the GPL/LGPL components whose MSYS2 binary packages shipped no
`share/licenses` file, plus Python's OpenSSL. They were extracted from the exact MSYS2 source
packages named in `../source-manifest.json` (or, for OpenSSL 3.0.16, from the OpenSSL tag used by
python.org), so the text matches the shipped version.

| Directory | Component | Licence | Binary package |
|---|---|---|---|
| `ffmpeg/` | FFmpeg 9.1 | GPL-3.0-or-later (also GPLv2/LGPLv3 texts) | `mingw-w64-clang-x86_64-ffmpeg-9.1-2` |
| `x264/` | x264 r3222 | GPL-2.0-or-later | `...-libx264-0.165.r3222.b35605a-3` |
| `x265/` | x265 4.3 | GPL-2.0-or-later | `...-x265-4.3-1` |
| `xvidcore/` | Xvid 1.3.7 | GPL-2.0-or-later | `...-xvidcore-1.3.7-5` |
| `rtmpdump/` | rtmpdump 2.6 | GPL-2.0-or-later | `...-rtmpdump-2.6-2` |
| `lame/` | LAME 4.0 | LGPL-2.0 | `...-lame-4.0-1` |
| `gmp/` | GMP 6.3.0 | LGPL-3.0-or-later / GPL-2.0-or-later | `...-gmp-6.3.0-2` |
| `gnutls/` | GnuTLS 3.8.14 | LGPL-2.1-or-later | `...-gnutls-3.8.14-1` |
| `nettle/` | Nettle 4.0 | LGPL-3.0-or-later / GPL-2.0-or-later | `...-nettle-4.0-1` |
| `libidn2/` | libidn2 2.3.8 | LGPL-3.0-or-later / GPL-2.0-or-later | `...-libidn2-2.3.8-5` |
| `libssh/` | libssh 0.12.2 | LGPL-2.1-or-later | `...-libssh-0.12.2-2` |
| `libtheora/` | libtheora 1.2.0 | BSD-3-Clause | `...-libtheora-1.2.0-2` |
| `libvorbis/` | libvorbis 1.3.7 | BSD-3-Clause | `...-libvorbis-1.3.7-3` |
| `libvpx/` | libvpx 1.17.0 | BSD-3-Clause | `...-libvpx-1.17.0-1` | |
| `opencore-amr/` | opencore-amr 0.1.6 | Apache-2.0 | `...-opencore-amr-0.1.6-1` |
| `p11-kit/` | p11-kit 0.26.6 | BSD-3-Clause | `...-p11-kit-0.26.6-1` |
| `python-openssl/` | OpenSSL 3.0.16 | Apache-2.0 | bundled in `python/` |
| `GPL-3.0.txt` | top-level GPLv3 text | GPL-3.0 | the combined distribution |
| `MPL-2.0.txt` | curl CA bundle (`packaging/certs/ca-bundle.crt`) | MPL-2.0 | `https://curl.se/ca/cacert.pem` |
