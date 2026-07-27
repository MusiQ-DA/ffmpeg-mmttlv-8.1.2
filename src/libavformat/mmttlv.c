/*
 * MMT protocol over TLV packets (MMT/TLV) demuxer, as defined in ARIB STD-B32.
 * Copyright (c) 2023 SuperFashi
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "config_components.h"

#include "libavutil/mem.h"
#include "libavutil/intreadwrite.h"
#include "avformat.h"
#include "avio_internal.h"
#include "demux.h"
#include "internal.h"
#include "mmtp.h"

#define HEADER_BYTE 0b01111111

enum {
    UNDEFINED_PACKET            = 0x00,
    IPV4_PACKET                 = 0x01,
    IPV6_PACKET                 = 0x02,
    HEADER_COMPRESSED_IP_PACKET = 0x03,
    TRANSMISSION_CONTROL_PACKET = 0xFE,
    NULL_PACKET                 = 0xFF,
};

enum {
    CONTEXT_IDENTIFICATION_PARTIAL_IPV4_AND_PARTIAL_UDP_HEADER = 0x20,
    CONTEXT_IDENTIFICATION_IPV4_HEADER                         = 0x21,
    CONTEXT_IDENTIFICATION_PARTIAL_IPV6_AND_PARTIAL_UDP_HEADER = 0x60,
    CONTEXT_IDENTIFICATION_NO_COMPRESSED_HEADER                = 0x61,
};

static int mmttlv_probe(const AVProbeData *p)
{
    size_t   i, j;
    uint8_t  packet_type;
    uint16_t data_length;

    int processed  = 0;
    int recognized = 0;

    for (i = 0; i + 4 < p->buf_size && processed < 100;) {
        if (p->buf[i] != HEADER_BYTE) {
            ++i;
            continue;
        }
        ++processed;

        packet_type = p->buf[i + 1];
        data_length = AV_RB16(p->buf + i + 2);
        i += 4;

        if (packet_type == HEADER_COMPRESSED_IP_PACKET) {
            if (data_length < 3 || i + 2 >= p->buf_size) goto skip;
            switch (p->buf[i + 2]) {
            case CONTEXT_IDENTIFICATION_PARTIAL_IPV4_AND_PARTIAL_UDP_HEADER:
            case CONTEXT_IDENTIFICATION_IPV4_HEADER:
            case CONTEXT_IDENTIFICATION_PARTIAL_IPV6_AND_PARTIAL_UDP_HEADER:
            case CONTEXT_IDENTIFICATION_NO_COMPRESSED_HEADER:
                ++recognized;
                i += data_length;
            }
        } else if (packet_type == NULL_PACKET) {
            // null packets should contain all 0xFFs
            for (j = i; j < i + data_length && j < p->buf_size; ++j) {
                if (p->buf[j] != 0xFF) goto skip;
            }
            ++recognized;
            i += data_length;
        }

        skip:;
    }

    return recognized * AVPROBE_SCORE_MAX / FFMAX(processed, 10);
}

struct MMTTLVContext {
    struct Program {
        uint32_t       cid;
        MMTPContext    *mmtp;
        struct Program *next;
    } *programs;

    int64_t last_pos;
    size_t  resync_size;

    size_t  cap;
    uint8_t *buf;

    /* Loss accounting. Every path below that discards data is deliberately
     * non-fatal, which means a degraded stream looks exactly like a healthy one
     * from the outside — the caller's own counters all read zero while frames go
     * missing. These make the discarding visible. Reported together, rate-limited,
     * at WARNING so they show up wherever av_log is being collected. */
    uint64_t stat_resyncs;        /* successful resyncs */
    uint64_t stat_resync_bytes;   /* bytes skipped getting back in sync */
    uint64_t stat_resync_failed;  /* gave up inside the resync window */
    uint64_t stat_framing;        /* TLV header byte was not where it should be */
    uint64_t stat_malformed;      /* payload the MMTP layer rejected */
    uint64_t stat_unknown_type;   /* TLV packet type we do not handle */
    uint64_t stat_packets;        /* TLV packets consumed, for the rate */
    uint64_t stat_next_report;
};

/* Summarises what has been thrown away, roughly once per 100k TLV packets. */
static void mmttlv_report_losses(AVFormatContext *s, struct MMTTLVContext *ctx)
{
    if (ctx->stat_packets < ctx->stat_next_report)
        return;
    ctx->stat_next_report = ctx->stat_packets + 100000;

    if (ctx->stat_resyncs || ctx->stat_resync_failed || ctx->stat_framing ||
        ctx->stat_malformed || ctx->stat_unknown_type)
        av_log(s, AV_LOG_WARNING,
               "MMTTLV loss: %llu pkts, resync %llu (%llu bytes skipped, %llu failed), "
               "framing %llu, malformed %llu, unknown-type %llu\n",
               (unsigned long long) ctx->stat_packets,
               (unsigned long long) ctx->stat_resyncs,
               (unsigned long long) ctx->stat_resync_bytes,
               (unsigned long long) ctx->stat_resync_failed,
               (unsigned long long) ctx->stat_framing,
               (unsigned long long) ctx->stat_malformed,
               (unsigned long long) ctx->stat_unknown_type);
}

static int mmttlv_read_ipv6_packet(
    struct MMTTLVContext *ctx, AVFormatContext *s, AVPacket *pkt,
    const uint8_t *buf, uint16_t size)
{
    uint8_t  next_header;
    uint16_t payload_length;
    uint16_t dst_port;

    // 1. parse ipv6 header
    if (size < 40) return AVERROR_INVALIDDATA;
    next_header = buf[6];
    size -= 40;
    buf += 40;

    if (next_header != 17) return pkt == NULL ? 0 : FFERROR_REDO;
    // 2. parse udp header
    if (size < 8) return AVERROR_INVALIDDATA;
    dst_port       = AV_RB16(buf + 2);
    payload_length = AV_RB16(buf + 4);
    // TODO: checksum
    size -= 8;
    buf += 8;

    if (size != payload_length - 8) return AVERROR_INVALIDDATA;
    if (dst_port == 123) {
        // NTP
        return pkt == NULL ? 0 : FFERROR_REDO;
    }
    // Unsupported destination port: skip this packet rather than aborting.
    return pkt == NULL ? 0 : FFERROR_REDO;
}

static int mmttlv_read_compressed_ip_packet(
    struct MMTTLVContext *ctx, AVFormatContext *s, AVPacket *pkt,
    const uint8_t *buf, uint16_t size)
{
    // partial udp header are udp header without data length (16 bits) and checksum (16 bits)
#define PARTIAL_UDP_HEADER_LENGTH (8 - 4)
    // partial ipv6 header are ipv6 header without payload length (16 bits)
#define PARTIAL_IPV6_HEADER_LENGTH (40 - 2)

    uint32_t       context_id;
    struct Program *program;

    if (size < 3)
        return AVERROR_INVALIDDATA;
    context_id = AV_RB16(buf) >> 4;
    buf += 3;
    size -= 3;

    for (program = ctx->programs; program != NULL; program = program->next)
        if (program->cid == context_id)
            break;

    if (program == NULL) {
        AVProgram *p = av_new_program(s, context_id);
        if (p == NULL) return AVERROR(errno);

        program = av_malloc(sizeof(struct Program));
        if (program == NULL) return AVERROR(errno);

        program->mmtp = ff_mmtp_parse_open(p);
        program->next = ctx->programs;
        ctx->programs = program;
        program->cid  = context_id;
    }

    switch (buf[-1]) {
    case CONTEXT_IDENTIFICATION_PARTIAL_IPV4_AND_PARTIAL_UDP_HEADER:
    case CONTEXT_IDENTIFICATION_IPV4_HEADER:
        // IPv4 compressed headers are not carried by BS4K MMT; skip them.
        return pkt == NULL ? 0 : FFERROR_REDO;
    case CONTEXT_IDENTIFICATION_PARTIAL_IPV6_AND_PARTIAL_UDP_HEADER:
        if (size < PARTIAL_IPV6_HEADER_LENGTH + PARTIAL_UDP_HEADER_LENGTH)
            return AVERROR_INVALIDDATA;
        size -= PARTIAL_IPV6_HEADER_LENGTH + PARTIAL_UDP_HEADER_LENGTH;
        buf += PARTIAL_IPV6_HEADER_LENGTH + PARTIAL_UDP_HEADER_LENGTH;
    case CONTEXT_IDENTIFICATION_NO_COMPRESSED_HEADER:
        break;
    default:
        return AVERROR_INVALIDDATA;
    }

    return ff_mmtp_parse_packet(program->mmtp, s, pkt, buf, size);
}

static int mmttlv_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    uint8_t              header[4];
    uint16_t             size;
    int                  err;
    struct MMTTLVContext *ctx = s->priv_data;
    int64_t              pos  = avio_tell(s->pb);

    if (pos < 0) return (int) pos;
    if (pos != ctx->last_pos) {
        const int64_t start_pos = pos;
        ctx->last_pos = pos;

        while (pos - ctx->last_pos < ctx->resync_size) {
            if ((err = ffio_ensure_seekback(s->pb, 4)) < 0)
                return err;

            if ((err = avio_read(s->pb, header, 4)) < 0)
                return avio_feof(s->pb) ? AVERROR_EOF : err;

            if (header[0] != HEADER_BYTE) {
                if ((pos = avio_seek(s->pb, -3, SEEK_CUR)) < 0)
                    return (int) pos;
                continue;
            }

            size = AV_RB16(header + 2);

            if ((pos = avio_seek(s->pb, -4, SEEK_CUR)) < 0)
                return (int) pos;

            if ((err = ffio_ensure_seekback(s->pb, 4 + size + 1)) < 0)
                return err;

            if ((pos = avio_skip(s->pb, 4 + size)) < 0)
                return (int) pos;

            if ((err = avio_read(s->pb, header, 1)) < 0)
                return avio_feof(s->pb) ? AVERROR_EOF : err;

            if (header[0] == HEADER_BYTE) {
                // found HEADER, [size], HEADER, should be good
                if ((pos = avio_seek(
                    s->pb, -(int64_t) (size) - 1 - 4, SEEK_CUR)) < 0)
                    return (int) pos;
                goto success;
            }

            if ((pos = avio_seek(
                s->pb, -(int64_t) (size) - 1 - 3, SEEK_CUR)) < 0)
                return (int) pos;
        }
        // No TLV framing found within the resync window. Returning AVERROR_INVALIDDATA
        // here is fatal: the ffmpeg CLI aborts on a demuxer error, so a single burst of
        // corruption tears down the whole remux mid-broadcast (observed on BS8K roughly
        // once a minute — the player then sat on its loading spinner while the app
        // relaunched ffmpeg). Ask the caller for another read instead; the scan resumes
        // from the position we reached, so corruption costs a few frames, not the
        // stream. Header probing (pkt == NULL) still needs the hard error.
        ctx->stat_resync_failed++;
        av_log(s, AV_LOG_WARNING,
               "TLV resync failed within %zu bytes — continuing\n", ctx->resync_size);
        ctx->last_pos = -1;  // stay in resync mode on the next call
        return pkt == NULL ? AVERROR_INVALIDDATA : FFERROR_REDO;

        success:
        ctx->stat_resyncs++;
        ctx->stat_resync_bytes += (uint64_t) (pos > start_pos ? pos - start_pos : 0);
        ctx->last_pos = pos;

        for (struct Program *program = ctx->programs;
             program != NULL; program = program->next)
            ff_mmtp_reset_state(program->mmtp);
    }

    if (pkt != NULL) pkt->pos = ctx->last_pos;
    if ((err = ffio_read_size(s->pb, header, 4)) < 0)
        return avio_feof(s->pb) ? AVERROR_EOF : err;
    ctx->last_pos += 4;

    if (header[0] != HEADER_BYTE) {
        // Framing error — force resync on next call by invalidating last_pos.
        ctx->stat_framing++;
        ctx->last_pos = -1;
        return pkt == NULL ? 0 : FFERROR_REDO;
    }

    ctx->stat_packets++;
    size = AV_RB16(header + 2);
    if (header[1] == NULL_PACKET) {
        if ((ctx->last_pos = avio_skip(s->pb, size)) < 0)
            return (int) ctx->last_pos;
        return pkt == NULL ? 0 : FFERROR_REDO;
    }

    if (ctx->cap < size) {
        av_free(ctx->buf);
        if ((ctx->buf = av_malloc(ctx->cap = size)) == NULL)
            return AVERROR(errno);
    }
    if ((err = ffio_read_size(s->pb, ctx->buf, size)) < 0)
        return avio_feof(s->pb) ? AVERROR_EOF : err;
    ctx->last_pos += size;

    switch (header[1]) {
    case IPV6_PACKET:
        err = mmttlv_read_ipv6_packet(ctx, s, pkt, ctx->buf, size);
        break;
    case HEADER_COMPRESSED_IP_PACKET:
        err = mmttlv_read_compressed_ip_packet(ctx, s, pkt, ctx->buf, size);
        break;
    default:
        // Unknown TLV packet type: skip rather than aborting the whole stream.
        ctx->stat_unknown_type++;
        err = pkt == NULL ? 0 : FFERROR_REDO;
        break;
    }
    // Tolerate occasional MMT/TLV payload corruption (e.g. from tuner
    // instability, signal degradation, or broadcast-state transitions during
    // 放送休止). Skip the malformed packet and continue reading instead of
    // aborting the entire stream.
    if (err == AVERROR_INVALIDDATA) {
        ctx->stat_malformed++;
        av_log(s, AV_LOG_VERBOSE, "MMTTLV: dropping malformed payload\n");
        mmttlv_report_losses(s, ctx);
        return pkt == NULL ? 0 : FFERROR_REDO;
    }
    mmttlv_report_losses(s, ctx);
    return err;
}

static int mmttlv_read_header(AVFormatContext *s)
{
    int64_t              pos;
    int64_t              allow = s->probesize;
    struct MMTTLVContext *ctx  = s->priv_data;

    ctx->last_pos = avio_tell(s->pb);
    if (ctx->last_pos < 0)
        return (int) ctx->last_pos;
    ctx->last_pos -= 1; // force resync

    ctx->resync_size = 4096;
    s->ctx_flags |= AVFMTCTX_NOHEADER;

    if (!s->pb->seekable)
        return 0;

    if ((pos = avio_tell(s->pb)) < 0)
        return (int) pos;

    while (s->nb_streams <= 0 && allow > 0) {
        const int64_t cur = ctx->last_pos;
        const int     err = mmttlv_read_packet(s, NULL);
        if (err < 0) return err;
        allow -= ctx->last_pos - cur;
    }

    ctx->last_pos = avio_tell(s->pb);
    if (ctx->last_pos < 0)
        return (int) ctx->last_pos;

    if ((pos = avio_seek(s->pb, pos, SEEK_SET)) < 0)
        return (int) pos;

    return 0;
}

static int mmttlv_read_close(AVFormatContext *ctx)
{
    struct Program       *program;
    struct MMTTLVContext *priv = ctx->priv_data;
    for (program = priv->programs; program != NULL;) {
        struct Program *next = program->next;
        ff_mmtp_parse_close(program->mmtp);
        av_free(program);
        program = next;
    }
    priv->programs = NULL;
    priv->cap      = 0;
    av_freep(&priv->buf);
    return 0;
}

static int64_t mmttlv_read_timestamp(
    struct AVFormatContext *s, int stream_index,
    int64_t *pos, int64_t pos_limit)
{
    struct MMTTLVContext *ctx = s->priv_data;

    if ((*pos = avio_seek(s->pb, *pos, SEEK_SET)) < 0)
        return (int) *pos;

    while (pos_limit > 0) {
        AVPacket      packet = {0};
        const int     err    = mmttlv_read_packet(s, &packet);
        const int64_t ts     = packet.dts;
        const int64_t off    = packet.pos;
        const int     sid    = packet.stream_index;
        av_packet_unref(&packet);
        if (err >= 0 && (stream_index < 0 || sid == stream_index)) {
            *pos = off;
            return ts;
        }
        pos_limit -= ctx->last_pos - *pos;
        *pos = ctx->last_pos;
        if (err < 0 && err != FFERROR_REDO)
            return AV_NOPTS_VALUE;
    }

    return AV_NOPTS_VALUE;
}

#if CONFIG_MMTTLV_DEMUXER
const FFInputFormat ff_mmttlv_demuxer = {
    .p.name         = "mmttlv",
    .p.long_name    = NULL_IF_CONFIG_SMALL(
        "MMT protocol over TLV packets (ARIB STD-B32)"),
    .p.flags        = AVFMT_SHOW_IDS,
    .priv_data_size = sizeof(struct MMTTLVContext),
    .flags_internal = FF_INFMT_FLAG_INIT_CLEANUP,
    .read_probe     = mmttlv_probe,
    .read_header    = mmttlv_read_header,
    .read_packet    = mmttlv_read_packet,
    .read_close     = mmttlv_read_close,
    .read_timestamp = mmttlv_read_timestamp,
};
#endif