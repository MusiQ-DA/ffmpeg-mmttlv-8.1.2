#!/usr/bin/env bash
#
# Build FFmpeg n8.1.2 with the MMT/TLV (ARIB STD-B32) demuxer for Japanese
# BS4K (ISDB-S3) streams.
#
#   ./build.sh          # minimal build (mmttlv demuxer + mpegts + aac) — enough
#                       #   to remux a BS4K stream to MPEG-TS for a normal player
#   ./build.sh full     # full build (matches a typical EPGStation ffmpeg:
#                       #   videotoolbox / libx264 / libx265 / libvpx / libvorbis /
#                       #   libopus / libmp3lame / libtheora / libass / libaribb24)
#
# Requires: git, a C compiler, make, pkg-config. The "full" build additionally
# requires the corresponding libraries (on macOS: `brew install x264 x265 libvpx
# opus lame libvorbis theora libass freetype aribb24 pkg-config`).

set -euo pipefail

FFMPEG_TAG="n8.1.2"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="${WORK:-$HERE/build}"
MODE="${1:-minimal}"

echo ">> Cloning FFmpeg $FFMPEG_TAG"
rm -rf "$WORK"
git clone --depth 1 -b "$FFMPEG_TAG" https://git.ffmpeg.org/ffmpeg.git "$WORK"

echo ">> Adding MMT/TLV demuxer sources"
cp "$HERE/src/libavformat/mmttlv.c" \
   "$HERE/src/libavformat/mmtp.c" \
   "$HERE/src/libavformat/mmtp.h" \
   "$WORK/libavformat/"

echo ">> Registering the demuxer (allformats.c + Makefile)"
git -C "$WORK" apply "$HERE/registration.patch"

echo ">> Patching AAC-LATM decoder for multi-program support (BS8K)"
git -C "$WORK" apply "$HERE/aac-latm-multi-program.patch"

cd "$WORK"
if [ "$MODE" = "full" ]; then
  echo ">> Configuring (full)"
  PKG_CONFIG_PATH="${PKG_CONFIG_PATH:-/opt/homebrew/lib/pkgconfig}" ./configure \
    --enable-gpl --enable-version3 --enable-nonfree --enable-videotoolbox \
    --enable-libx264 --enable-libx265 --enable-libvpx --enable-libopus \
    --enable-libmp3lame --enable-libvorbis --enable-libtheora --enable-libass \
    --enable-libfreetype --enable-libaribb24 \
    --extra-cflags=-I/opt/homebrew/include --extra-ldflags=-L/opt/homebrew/lib \
    --disable-debug --disable-doc
else
  echo ">> Configuring (minimal)"
  ./configure --disable-autodetect --disable-doc
fi

echo ">> Building"
make -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc)"

echo
echo ">> Done: $WORK/ffmpeg"
"$WORK/ffmpeg" -hide_banner -demuxers | grep mmttlv || true
