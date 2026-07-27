#!/usr/bin/env bash
#
# Build the MMT/TLV-capable FFmpeg as *shared libraries* and install them under
# dist/, so mpv (and therefore libmpv, and therefore Meruru) can be linked
# against a libavformat that knows the mmttlv demuxer.
#
# WHY: Meruru used to run a separate ffmpeg process to remux MMT/TLV into
# MPEG-TS and hand it to mpv over a loopback socket. That split costs frames on
# BS8K: the player's hesitations propagate back up the connection, ffmpeg stops
# reading Mirakurun, and the tuner discards what it cannot hand over. Measured
# over 240s of live BS8K, one process demuxing and decoding delivered 14358 of
# 14386 expected frames (99.8%), while the two-process pipeline delivered
# 13799-14054 (95.9-97.7%). Teaching mpv the demuxer removes the split entirely.
#
#   ./build-libs.sh          # build + install into dist/
#
# Requires the same toolchain as build.sh. The CLI build in build/ is left alone.
set -euo pipefail

FFMPEG_TAG="n8.1.2"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="${WORK:-$HERE/build-shared}"
PREFIX="${PREFIX:-$HERE/dist}"

if [ ! -d "$WORK" ]; then
  echo ">> Cloning FFmpeg $FFMPEG_TAG into $WORK"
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

  echo ">> Configuring (shared libraries)"
  cd "$WORK"
  PKG_CONFIG_PATH="${PKG_CONFIG_PATH:-/opt/homebrew/lib/pkgconfig}" ./configure \
    --prefix="$PREFIX" \
    --enable-shared --disable-static \
    --disable-programs --disable-doc \
    --enable-gpl --enable-version3 --enable-videotoolbox \
    --enable-libx264 --enable-libx265 --enable-libopus --enable-libmp3lame \
    --enable-libvorbis --enable-libass --enable-libfreetype --enable-libaribb24 \
    --extra-cflags=-I/opt/homebrew/include --extra-ldflags=-L/opt/homebrew/lib \
    --disable-debug
else
  echo ">> Reusing existing $WORK"
  # Re-copy the demuxer sources. They live in src/ and are only copied in on the
  # initial clone, so without this an edit to src/libavformat/mmttlv.c rebuilds
  # and installs a library that does not contain it — the build succeeds, the
  # timestamps all look right, and the change simply is not there. Cost an hour
  # on 2026-07-27.
  cp "$HERE/src/libavformat/mmttlv.c" \
     "$HERE/src/libavformat/mmtp.c" \
     "$HERE/src/libavformat/mmtp.h" \
     "$WORK/libavformat/"
  cd "$WORK"
fi

echo ">> Building"
make -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc)"

echo ">> Installing into $PREFIX"
make install

echo
echo ">> Done. Verify the demuxer is present:"
PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig" pkg-config --modversion libavformat
echo "   (point mpv's build at PKG_CONFIG_PATH=$PREFIX/lib/pkgconfig)"
