#!/usr/bin/env bash
# Build a minimal static FFmpeg for Linux desktop releases.
# Keeps only the containers/codecs YataiDON plays, so the binary links no
# shared libav*/codec libraries and the release needs no lib/ bundle.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FFMPEG_VERSION="${FFMPEG_VERSION:-8.1.2}"
FFMPEG_SHA256="${FFMPEG_SHA256:-464beb5e7bf0c311e68b45ae2f04e9cc2af88851abb4082231742a74d97b524c}"
OUT_DIR="${OUT_DIR:-$REPO_ROOT/.linux-ffmpeg}"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/ffmpeg-linux.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

curl --fail --location --retry 3 "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz" -o "$BUILD_DIR/ffmpeg.tar.xz"
echo "$FFMPEG_SHA256  $BUILD_DIR/ffmpeg.tar.xz" | sha256sum -c -
tar -xJf "$BUILD_DIR/ffmpeg.tar.xz" -C "$BUILD_DIR"
cd "$BUILD_DIR/ffmpeg-$FFMPEG_VERSION"

# An .mpg file does not name its video codec: the mpegvideo and h264 demuxers are what recognises it.
./configure \
    --prefix="$OUT_DIR" \
    --disable-autodetect --disable-everything --disable-iconv \
    --disable-gpl --disable-nonfree --disable-version3 \
    --enable-avcodec --enable-avformat --enable-avutil --enable-swscale --enable-swresample \
    --disable-avdevice --disable-avfilter \
    --disable-network --disable-programs --disable-doc --disable-debug \
    --disable-shared --enable-static --enable-pic \
    --enable-protocol=file \
    --enable-demuxer=avi,flv,flac,matroska,mov,mp3,aac,ogg,wav,mpegts,mpegps,asf,mpegvideo,h264 \
    --enable-decoder=aac,ac3,flv,flac,h264,hevc,mjpeg,mp3,mp3float,mpeg1video,mpeg2video,mpeg4,msmpeg4v1,msmpeg4v2,msmpeg4v3,mp2,opus,pcm_f32le,pcm_s16le,pcm_s24le,pcm_s32le,pcm_u8,theora,vc1,vorbis,vp8,vp9,wmav1,wmav2,wmv1,wmv2,wmv3 \
    --enable-parser=aac,ac3,flac,h264,hevc,mpegaudio,mpeg4video,mpegvideo,opus,vc1,vorbis
make -j"${JOBS:-$(nproc)}"
make install
printf '\nFFmpeg ready: %s\n' "$OUT_DIR"
