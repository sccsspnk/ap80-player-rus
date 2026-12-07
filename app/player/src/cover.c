#include "cover.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/pixdesc.h>
#include <stdarg.h>

#define COVER_LOG "/mnt/sd_0/ap80dev/cover.log"
// Failures are written to the card, so a missing cover can be explained without a debugger.
static void cover_log(const char *path, const char *why) {
    FILE *f = fopen(COVER_LOG, "a");
    if (!f) return;
    fprintf(f, "%s: %s\n", why, path);
    fclose(f);
}

static int read_file(const char *path, uint8_t **data, size_t *len) {
    FILE *f = fopen(path, "rb");
    long n;
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 4 * 1024 * 1024) { fclose(f); return -1; }
    *data = malloc((size_t)n);
    if (!*data || fread(*data, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(*data); *data = NULL; return -1; }
    fclose(f);
    *len = (size_t)n;
    return 0;
}

// Embedded picture bytes (ID3 APIC, MP4 covr, FLAC/Vorbis picture block).
static int embedded_cover(const char *path, uint8_t **data, size_t *len) {
    AVFormatContext *fc = NULL;
    int rc = -1;
    if (avformat_open_input(&fc, path, NULL, NULL) != 0) { cover_log(path, "open failed"); return -1; }
    avformat_find_stream_info(fc, NULL);
    for (unsigned i = 0; i < fc->nb_streams && rc; i++) {
        AVStream *st = fc->streams[i];
        if (!(st->disposition & AV_DISPOSITION_ATTACHED_PIC) || st->attached_pic.size <= 0) continue;
        *data = malloc((size_t)st->attached_pic.size);
        if (*data) {
            memcpy(*data, st->attached_pic.data, (size_t)st->attached_pic.size);
            *len = (size_t)st->attached_pic.size;
            rc = 0;
        }
    }
    avformat_close_input(&fc);
    return rc;
}

// Folder picture next to the track: cover.jpg, folder.png, front.jpeg, ...
static int folder_cover(const char *path, uint8_t **data, size_t *len) {
    static const char *names[] = { "cover", "folder", "front", "Cover", "Folder", "Front" };
    static const char *exts[] = { ".jpg", ".jpeg", ".png", ".JPG", ".PNG" };
    char dir[512], full[600];
    const char *slash = strrchr(path, '/');
    if (!slash) return -1;
    snprintf(dir, sizeof dir, "%.*s", (int)(slash - path), path);
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        for (size_t j = 0; j < sizeof exts / sizeof exts[0]; j++) {
            snprintf(full, sizeof full, "%s/%s%s", dir, names[i], exts[j]);
            if (read_file(full, data, len) == 0) return 0;
        }
    return -1;
}

// Integer YCbCr -> RGB. Full-range (JPEG) or limited-range (video) input.
static uint32_t yuv_to_xrgb(int y, int cb, int cr, int full) {
    int r, g, b;
    if (full) {
        r = y + ((359 * (cr - 128)) >> 8);
        g = y - ((88 * (cb - 128) + 183 * (cr - 128)) >> 8);
        b = y + ((454 * (cb - 128)) >> 8);
    } else {
        int c = (y - 16) * 298;
        r = (c + 409 * (cr - 128) + 128) >> 8;
        g = (c - 100 * (cb - 128) - 208 * (cr - 128) + 128) >> 8;
        b = (c + 516 * (cb - 128) + 128) >> 8;
    }
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

// Pixel (x, y) of a decoded frame as XRGB, for the formats JPEG and PNG give.
static uint32_t frame_pixel(const AVFrame *f, const AVPixFmtDescriptor *d, int x, int y, int full) {
    if (f->format == AV_PIX_FMT_RGB24) {
        const uint8_t *p = f->data[0] + y * f->linesize[0] + x * 3;
        return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    }
    if (f->format == AV_PIX_FMT_RGBA) {
        const uint8_t *p = f->data[0] + y * f->linesize[0] + x * 4;
        return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    }
    if (f->format == AV_PIX_FMT_GRAY8) {
        uint8_t g = f->data[0][y * f->linesize[0] + x];
        return ((uint32_t)g << 16) | ((uint32_t)g << 8) | g;
    }
    if (d->nb_components >= 3 && !(d->flags & AV_PIX_FMT_FLAG_RGB)) {
        int cx = x >> d->log2_chroma_w, cy = y >> d->log2_chroma_h;
        int yv = f->data[0][y * f->linesize[0] + x];
        int cb = f->data[1][cy * f->linesize[1] + cx];
        int cr = f->data[2][cy * f->linesize[2] + cx];
        return yuv_to_xrgb(yv, cb, cr, full);
    }
    return 0;
}

static int decode_image(const uint8_t *buf, size_t len, AVFrame **out) {
    enum AVCodecID id = AV_CODEC_ID_NONE;
    const AVCodec *codec;
    AVCodecContext *cc;
    AVPacket *pkt;
    AVFrame *fr;
    int rc = -1;

    if (len > 8 && buf[0] == 0xFF && buf[1] == 0xD8) id = AV_CODEC_ID_MJPEG;
    else if (len > 8 && buf[0] == 0x89 && buf[1] == 'P' && buf[2] == 'N' && buf[3] == 'G') id = AV_CODEC_ID_PNG;
    if (id == AV_CODEC_ID_NONE) return -1;
    codec = avcodec_find_decoder(id);
    if (!codec) { cover_log("", id == AV_CODEC_ID_PNG ? "no PNG decoder in this FFmpeg build" : "no JPEG decoder in this FFmpeg build"); return -1; }
    cc = avcodec_alloc_context3(codec);
    pkt = av_packet_alloc();
    fr = av_frame_alloc();
    if (!cc || !pkt || !fr) goto done;
    if (avcodec_open2(cc, codec, NULL) < 0) goto done;
    if (av_new_packet(pkt, (int)len) < 0) goto done;
    memcpy(pkt->data, buf, len);
    if (avcodec_send_packet(cc, pkt) < 0) goto done;
    if (avcodec_receive_frame(cc, fr) < 0) goto done;
    *out = fr;
    fr = NULL;
    rc = 0;
done:
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&cc);
    return rc;
}

int cover_load(const char *path, uint32_t *dst, int w, int h) {
    uint8_t *buf = NULL;
    size_t len = 0;
    AVFrame *fr = NULL;
    const AVPixFmtDescriptor *d;
    int full, sw, sh, x, y, bw = w, bh = h, dw, dh, ox, oy;

    if (embedded_cover(path, &buf, &len) != 0 && folder_cover(path, &buf, &len) != 0) {
        cover_log(path, "no picture (no tag picture, no cover.jpg/folder.jpg/front.jpg next to it)");
        return 0;
    }
    if (decode_image(buf, len, &fr) != 0) { cover_log(path, "picture not decoded"); free(buf); return 0; }
    free(buf);

    d = av_pix_fmt_desc_get(fr->format);
    full = fr->color_range == AVCOL_RANGE_JPEG || fr->format == AV_PIX_FMT_YUVJ420P ||
           fr->format == AV_PIX_FMT_YUVJ422P || fr->format == AV_PIX_FMT_YUVJ444P;
    if (!d) { av_frame_free(&fr); return 0; }

    // Fit into w x h keeping the aspect ratio, nearest-neighbour sampling, black bars.
    sw = fr->width;
    sh = fr->height;
    if (sw * bh > sh * bw) { dw = bw; dh = sh * bw / sw; } else { dh = bh; dw = sw * bh / sh; }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    ox = (w - dw) / 2;
    oy = (h - dh) / 2;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) dst[y * w + x] = 0;
    for (y = 0; y < dh; y++)
        for (x = 0; x < dw; x++)
            dst[(oy + y) * w + ox + x] = frame_pixel(fr, d, x * sw / dw, y * sh / dh, full);
    av_frame_free(&fr);
    return 1;
}