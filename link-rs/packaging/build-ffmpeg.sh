#!/usr/bin/env bash
# Builds the ffmpeg program that Mirdain Forward Link runs, as its own process, to read RTSP
# cameras (src/printers/rtsp.rs). It's never linked into Link. A minimal build: the RTSP demuxer,
# the H.264, HEVC and MJPEG decoders, the fps, scale and format filters, and the MJPEG encoder
# writing JPEGs to a pipe, built with version3: this FFmpeg is LGPL-3.0. RTSPS (Bambu) uses
# OpenSSL on macOS and Linux, linked statically so ffmpeg needs only the system's libraries, and
# Windows' own TLS (Schannel) on Windows, where this runs in an MSYS2 MINGW64 shell and links
# MinGW's runtime statically.
# Usage: build-ffmpeg.sh <work dir> <output dir>
#   <output dir>/ffmpeg (ffmpeg.exe on Windows), FFmpeg-LICENSE (LGPL-3.0) and FFmpeg-SOURCE.txt
#   (where its source is)
set -euo pipefail
work=$(mkdir -p "$1" && cd "$1" && pwd)
out=$(mkdir -p "$2" && cd "$2" && pwd)
version=9.0.2
sha256=8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e
source_url="https://ffmpeg.org/releases/ffmpeg-$version.tar.xz"

if [[ ! -f "$work/ffmpeg-$version.tar.xz" ]]; then
    curl -fsSL "$source_url" -o "$work/ffmpeg-$version.tar.xz"
fi
# shasum on macOS, sha256sum on Linux and in MSYS2.
if command -v sha256sum > /dev/null; then check=(sha256sum -c -); else check=(shasum -a 256 -c -); fi
echo "$sha256  $work/ffmpeg-$version.tar.xz" | "${check[@]}"
rm -rf "$work/ffmpeg-$version"
tar -C "$work" -xJf "$work/ffmpeg-$version.tar.xz"

case $(uname) in
    MINGW* | MSYS*) windows=true exe=ffmpeg.exe ;;
    *) windows=false exe=ffmpeg ;;
esac
if $windows; then
    # Threads and TLS, which --disable-autodetect leaves off until named.
    tls=(--enable-schannel --enable-w32threads --extra-ldflags=-static)
    tls_notice="TLS uses Windows' own Schannel."
else
    # OpenSSL's static libraries, alone in a folder searched first, so the linker can't pick its
    # shared ones from their usual folder.
    if [[ $(uname) == Darwin ]]; then
        export PKG_CONFIG_PATH="$(brew --prefix openssl@3)/lib/pkgconfig"
        # Link's macOS baseline (CMAKE_OSX_DEPLOYMENT_TARGET in CMakeLists.txt).
        export MACOSX_DEPLOYMENT_TARGET=12.0
    fi
    openssl_lib=$(pkg-config --variable=libdir openssl)
    mkdir -p "$work/openssl-static"
    ln -sf "$openssl_lib/libssl.a" "$openssl_lib/libcrypto.a" "$work/openssl-static/"
    tls=(--enable-pthreads --enable-openssl --pkg-config-flags=--static --extra-ldflags="-L$work/openssl-static")
    tls_notice="OpenSSL is linked into it statically, under the Apache-2.0 (OpenSSL-LICENSE.txt)."
fi

configure=(
    --disable-shared --enable-static --enable-pic
    --disable-doc --disable-autodetect --disable-everything
    --disable-programs --enable-ffmpeg
    --disable-avdevice
    --enable-version3 --enable-network "${tls[@]}"
    --enable-protocol=tcp,udp,rtp,tls,http,pipe,file
    --enable-demuxer=rtsp,rtp,sdp
    --enable-parser=h264,hevc,mjpeg
    --enable-decoder=h264,hevc,mjpeg
    --enable-filter=fps,scale,format,null,buffer,buffersink
    --enable-encoder=mjpeg
    --enable-muxer=image2pipe
)
cd "$work/ffmpeg-$version"
./configure "${configure[@]}"
make -j"$(getconf _NPROCESSORS_ONLN)" "$exe"
cp "$exe" "$out/$exe"
strip "$out/$exe"
if [[ $(uname) == Darwin ]]; then codesign --force --sign - "$out/$exe"; fi
cp COPYING.LGPLv3 "$out/FFmpeg-LICENSE"
cat > "$out/FFmpeg-SOURCE.txt" <<EOF
ffmpeg here is FFmpeg $version (https://ffmpeg.org), licensed under the LGPL-3.0 (FFmpeg-LICENSE),
built unmodified from its source release:
  $source_url
  SHA-256 $sha256
configured with:
  ./configure ${configure[*]}
It runs as its own program; Mirdain Forward Link doesn't link it. $tls_notice
EOF
