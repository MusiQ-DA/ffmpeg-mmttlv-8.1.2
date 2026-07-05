# ffmpeg-mmttlv-8.1.2

FFmpeg **n8.1.2** with an **MMT/TLV (ARIB STD-B32) demuxer**, for playing/remuxing
Japanese **BS4K (新4K8K衛星放送 / ISDB-S3)** streams.

BS4K is carried as MMT over TLV packets, which stock FFmpeg (and players such as
VLC) cannot demux. This repo ports the MMT/TLV demuxer to the current FFmpeg
release so you can, for example, remux a Mirakurun BS4K stream into plain
MPEG-TS that any HEVC-capable player can handle:

```sh
ffmpeg -f mmttlv -i "http://mirakurun:40772/api/services/1100101/stream" \
       -map 0:v -map 0:a -c copy -f mpegts out.ts
```

## Credits

The MMT/TLV demuxer itself (`libavformat/mmttlv.c`, `mmtp.c`, `mmtp.h`) is the
work of **SuperFashi**, from the [`tlvmmt` branch of superfashi/FFmpeg](https://github.com/superfashi/FFmpeg/tree/tlvmmt)
(originally based on FFmpeg ~7.1 / libavformat 61). Those files are unmodified
FFmpeg source and remain **LGPL-2.1-or-later**; their copyright headers are kept
intact.

This repo only:

1. **Ports** that demuxer to FFmpeg **n8.1.2** (libavformat 62) — it compiles
   unchanged; only the two-line registration below is needed.
2. **Fixes an early-abort regression** on FFmpeg 8.x (see below).

## The 8.x fix

On FFmpeg 8.x the CLI demux loop treats a demuxer returning `AVERROR_PATCHWELCOME`
as fatal, so the stream aborts after ~2 seconds when the first unsupported TLV
packet (full IPv6 / IPv4 / unknown type — none of which carry the BS4K media)
is hit. The fix makes those cases **skip and continue** (`FFERROR_REDO`), exactly
like the demuxer already does for NULL and NTP packets. See
[`skip-unsupported-tlv.patch`](skip-unsupported-tlv.patch) for the 4-line change;
it is already applied to the bundled `src/libavformat/mmttlv.c`.

With the fix, sustained live conversion works (verified: 25 s of live BS4K → 78 MB
MPEG-TS, no errors; VLC decodes the result at 3840×2160 / 10-bit / 59.94 fps).

## Contents

| Path | What |
|------|------|
| `src/libavformat/mmttlv.c` | MMT/TLV demuxer (SuperFashi) + the skip fix |
| `src/libavformat/mmtp.c`, `mmtp.h` | MMTP parser (SuperFashi), unchanged |
| `registration.patch` | Registers the demuxer in `allformats.c` + `libavformat/Makefile` |
| `skip-unsupported-tlv.patch` | The 4-line 8.x fix, as a diff against SuperFashi's original |
| `build.sh` | Clone n8.1.2, apply, and build |

## Build

```sh
./build.sh          # minimal (mmttlv demuxer + mpegts + aac) — good enough to remux
./build.sh full     # full features (videotoolbox / x264 / x265 / vpx / vorbis /
                    #   opus / mp3lame / theora / libass / aribb24) — e.g. for EPGStation
```

The resulting binary is at `build/ffmpeg`.

## License

The FFmpeg-derived files are **LGPL-2.1-or-later** (see their headers). The
registration/build glue in this repo is provided under the same terms.
