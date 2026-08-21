#!/usr/bin/env bash
#
# Build *just* the AAC decoder as shared libraries and install them under
# dist-aac/, for Meruru to link against.
#
# WHY: BS8K's main audio track is 22.2ch (channelConfiguration 13), and nothing
# on the platform will decode it. Measured 2026-08-03 against a live capture:
#
#   CoreAudio (AudioToolbox)  AAC is 1-8ch only; AudioConverterNew → 'fmt?'
#   fdk-aac 2.0.3             919/919 frames rejected, TRANSPORT_SYNC_ERROR
#   faad2 2.11.2              NeAACDecInit2 → rc=-3 at init
#   libavcodec aac_latm       919/919 decoded, 24ch @ 48kHz, layout "22.2"
#
# Both fdk-aac and faad2 handle the LATM framing itself perfectly — each decodes
# the same programme's 5.1ch track end to end — and fail only on the channel
# configuration value. So this is not about LATM; it is about 22.2 specifically.
#
# This is deliberately not the build-libs.sh output: that one is a full FFmpeg
# for libmpv (libavcodec alone is 13.8MB). Configured down to one decoder the
# three libraries come to 1.0MB, which is the size of the two the app already
# bundles.
#
#   ./build-aac-libs.sh      # build + install into dist-aac/
#
# The CLI build in build/ and the shared build in build-shared/ are left alone.
set -euo pipefail

FFMPEG_TAG="n8.1.2"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="${WORK:-$HERE/build-aac}"
PREFIX="${PREFIX:-$HERE/dist-aac}"

if [ ! -d "$WORK" ]; then
  echo ">> Cloning FFmpeg $FFMPEG_TAG into $WORK"
  git clone --depth 1 -b "$FFMPEG_TAG" https://git.ffmpeg.org/ffmpeg.git "$WORK"

  # The same LATM fixes the CLI build carries. BS8K needs both of them: its 5.1
  # track packs several payloads into one AudioMuxElement, and its multi-program
  # configs are unparseable — untreated, either one returns AVERROR_INVALIDDATA
  # and kills the decode.
  echo ">> Patching AAC-LATM decoder for ISDB-S3"
  git -C "$WORK" apply "$HERE/aac-latm-multi-program.patch"
fi

cd "$WORK"

# One decoder, no demuxers, no filters, no CLI. `aac` has to come along because
# `aac_latm` is a thin wrapper over it.
./configure \
  --prefix="$PREFIX" \
  --disable-everything \
  --disable-programs --disable-doc --disable-network --disable-autodetect --disable-debug \
  --disable-avdevice --disable-avformat --disable-avfilter --disable-swscale \
  --enable-swresample \
  --enable-decoder=aac --enable-decoder=aac_latm \
  --enable-shared --disable-static --enable-small

make -j"$(sysctl -n hw.ncpu)"
make install

echo
echo ">> Installed into $PREFIX"
du -ch "$PREFIX"/lib/*.dylib | tail -1
echo ">> Point Meruru at it with:"
echo "   PKG_CONFIG_PATH=$PREFIX/lib/pkgconfig"
