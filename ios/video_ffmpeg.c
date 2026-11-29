/* Direct .zmp (Indeo 5 AVI) playback through FFmpeg's libavformat/libavcodec -- the same decoder VLC uses.
 * Compiled only when ios/build_ffmpeg.sh has produced ios/ffmpeg-ios (build.sh adds -DTMU_FFMPEG). */
#ifdef TMU_FFMPEG
#include <stdio.h>
#include <stdint.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <stdlib.h>
#include <string.h>

static AVFormatContext *fc;
static AVCodecContext *cc;
static AVPacket *pkt;
static AVFrame *frm;
static struct SwsContext *sws;
static int vs = -1, draining = 0, eof = 0;
static int64_t riff_end = 0;   /* end of the AVI as declared by its RIFF header; anything after it is leftover garbage (see below) */

/* Some .zmp files (prolo.ZMP) were written over a longer older file and never truncated: after the real AVI (RIFF size) there are
 * leftover frames/audio of the old version (+22 s of video). Windows/DirectShow stops at the RIFF size, so we do too. Returns 0 = no limit. */
static int64_t zmp_riff_end(const char *path) {
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    uint8_t h[12]; int64_t end = 0;
    if (fread(h, 1, 12, f) == 12 && !memcmp(h, "RIFF", 4) && !memcmp(h + 8, "AVI ", 4)) {
        uint32_t sz = h[4] | (h[5] << 8) | (h[6] << 16) | ((uint32_t)h[7] << 24);
        fseek(f, 0, SEEK_END); long fsz = ftell(f);
        if ((int64_t)sz + 8 > 0 && (int64_t)sz + 8 + 16 < fsz) end = (int64_t)sz + 8;   /* only when there really is trailing data */
    }
    fclose(f); return end;
}

void ffv_close(void) {
    if (sws) { sws_freeContext(sws); sws = NULL; }
    if (frm) av_frame_free(&frm);
    if (pkt) av_packet_free(&pkt);
    if (cc) avcodec_free_context(&cc);
    if (fc) avformat_close_input(&fc);
    vs = -1; draining = 0; eof = 0; riff_end = 0;
}

int ffv_open(const char *path, int *w, int *h, double *fps) {
    ffv_close();
    riff_end = zmp_riff_end(path);
    if (riff_end) fprintf(stderr, "  [ffv] %s has data after the AVI end (%lld): ignoring it\n", path, (long long)riff_end);
    if (avformat_open_input(&fc, path, NULL, NULL) < 0) { fc = NULL; fprintf(stderr, "  [ffv] cannot open %s\n", path); return 0; }
    if (avformat_find_stream_info(fc, NULL) < 0) { fprintf(stderr, "  [ffv] no stream info\n"); ffv_close(); return 0; }
    for (unsigned i = 0; i < fc->nb_streams; i++)
        if (fc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { vs = (int)i; break; }
    if (vs < 0) { fprintf(stderr, "  [ffv] no video stream\n"); ffv_close(); return 0; }
    AVStream *st = fc->streams[vs];
    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) { fprintf(stderr, "  [ffv] no decoder for codec id %d\n", (int)st->codecpar->codec_id); ffv_close(); return 0; }
    cc = avcodec_alloc_context3(dec);
    if (!cc || avcodec_parameters_to_context(cc, st->codecpar) < 0 || avcodec_open2(cc, dec, NULL) < 0) {
        fprintf(stderr, "  [ffv] decoder open failed (%s)\n", dec->name); ffv_close(); return 0; }
    pkt = av_packet_alloc(); frm = av_frame_alloc();
    if (!pkt || !frm) { ffv_close(); return 0; }
    *w = cc->width; *h = cc->height;
    double f = 0;
    if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) f = av_q2d(st->avg_frame_rate);
    else if (st->r_frame_rate.num > 0 && st->r_frame_rate.den > 0) f = av_q2d(st->r_frame_rate);
    *fps = f > 1.0 ? f : 15.0;
    fprintf(stderr, "  [ffv] %s %dx%d @%.2ffps via FFmpeg (%s)\n", path, *w, *h, *fps, dec->name);
    return 1;
}

/* next frame as RGB565 (little endian) into dst (w*h uint16); 1 = got a frame, 0 = end of stream */
int ffv_read(uint16_t *dst, int w, int h) {
    if (!fc || !cc) return 0;
    for (;;) {
        int r = avcodec_receive_frame(cc, frm);
        if (r == 0) {
            sws = sws_getCachedContext(sws, frm->width, frm->height, (enum AVPixelFormat)frm->format, w, h, AV_PIX_FMT_RGB565LE, SWS_BILINEAR, NULL, NULL, NULL);
            if (!sws) return 0;
            uint8_t *dp[4] = { (uint8_t *)dst, NULL, NULL, NULL }; int ds[4] = { w * 2, 0, 0, 0 };
            sws_scale(sws, (const uint8_t *const *)frm->data, frm->linesize, 0, frm->height, dp, ds);
            av_frame_unref(frm);
            return 1;
        }
        if (r == AVERROR_EOF) return 0;
        if (r != AVERROR(EAGAIN)) return 0;
        if (draining) return 0;
        for (;;) {
            int rr = av_read_frame(fc, pkt);
            if (rr >= 0 && riff_end && pkt->pos >= riff_end) { av_packet_unref(pkt); rr = AVERROR_EOF; }   /* leftover data behind the real AVI */
            if (rr < 0) { avcodec_send_packet(cc, NULL); draining = 1; break; }   /* flush decoder, then drain */
            if (pkt->stream_index == vs) { int sr = avcodec_send_packet(cc, pkt); av_packet_unref(pkt); if (sr >= 0 || sr == AVERROR(EAGAIN)) break; }
            else av_packet_unref(pkt);
        }
    }
}

/* ---- audio: decode the whole audio track of the .zmp to 16-bit interleaved PCM (cutscene clips are short) ---- */
#define FFV_AUDIO_MAX (96u * 1024u * 1024u)
void ffv_audio_free(uint8_t *p) { free(p); }

int ffv_audio(const char *path, uint8_t **out, uint32_t *len, int *ch, int *rate) {
    int ok = 0; uint8_t *buf = NULL; size_t used = 0, cap = 0;
    AVFormatContext *afc = NULL; AVCodecContext *acc = NULL; AVPacket *ap = NULL; AVFrame *af = NULL; SwrContext *swr = NULL;
    AVChannelLayout olay; memset(&olay, 0, sizeof olay);
    int64_t aend = zmp_riff_end(path);
    *out = NULL; *len = 0;
    if (avformat_open_input(&afc, path, NULL, NULL) < 0) { afc = NULL; return 0; }
    if (avformat_find_stream_info(afc, NULL) < 0) goto done;
    int as = -1;
    for (unsigned i = 0; i < afc->nb_streams; i++)
        if (afc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) { as = (int)i; break; }
    if (as < 0) { fprintf(stderr, "  [ffv] no audio stream in %s\n", path); goto done; }
    AVCodecParameters *par = afc->streams[as]->codecpar;
    const AVCodec *dec = avcodec_find_decoder(par->codec_id);
    if (!dec) { fprintf(stderr, "  [ffv] no audio decoder for codec id %d (tag 0x%x) -- enable it in build_ffmpeg.sh\n", (int)par->codec_id, par->codec_tag); goto done; }
    acc = avcodec_alloc_context3(dec);
    if (!acc || avcodec_parameters_to_context(acc, par) < 0 || avcodec_open2(acc, dec, NULL) < 0) { fprintf(stderr, "  [ffv] audio decoder open failed (%s)\n", dec->name); goto done; }
    int inch = acc->ch_layout.nb_channels; if (inch < 1) inch = par->ch_layout.nb_channels; if (inch < 1) inch = 2;
    int och = inch > 2 ? 2 : inch;
    int rt = acc->sample_rate > 0 ? acc->sample_rate : par->sample_rate; if (rt < 1000) rt = 22050;
    av_channel_layout_default(&olay, och);
    AVChannelLayout ilay; memset(&ilay, 0, sizeof ilay);
    if (acc->ch_layout.nb_channels > 0) av_channel_layout_copy(&ilay, &acc->ch_layout); else av_channel_layout_default(&ilay, inch);
    int sr = swr_alloc_set_opts2(&swr, &olay, AV_SAMPLE_FMT_S16, rt, &ilay, acc->sample_fmt, rt, 0, NULL);
    av_channel_layout_uninit(&ilay);
    if (sr < 0 || !swr || swr_init(swr) < 0) { fprintf(stderr, "  [ffv] swresample init failed\n"); goto done; }
    ap = av_packet_alloc(); af = av_frame_alloc(); if (!ap || !af) goto done;
    int flushing = 0;
    for (;;) {
        if (!flushing) {
            int rr = av_read_frame(afc, ap);
            if (rr >= 0 && aend && ap->pos >= aend) { av_packet_unref(ap); rr = AVERROR_EOF; }   /* leftover data behind the real AVI */
            if (rr < 0) { avcodec_send_packet(acc, NULL); flushing = 1; }
            else { if (ap->stream_index == as) avcodec_send_packet(acc, ap); av_packet_unref(ap); }
        }
        for (;;) {
            int r = avcodec_receive_frame(acc, af);
            if (r < 0) break;
            int maxo = swr_get_out_samples(swr, af->nb_samples) + 256;
            size_t need = used + (size_t)maxo * och * 2;
            if (need > FFV_AUDIO_MAX) { av_frame_unref(af); flushing = 2; break; }
            if (need > cap) { cap = need * 2; if (cap > FFV_AUDIO_MAX) cap = FFV_AUDIO_MAX; uint8_t *nb = realloc(buf, cap); if (!nb) { av_frame_unref(af); flushing = 2; break; } buf = nb; }
            uint8_t *dst = buf + used;
            int n = swr_convert(swr, &dst, maxo, (const uint8_t **)af->extended_data, af->nb_samples);
            if (n > 0) used += (size_t)n * och * 2;
            av_frame_unref(af);
        }
        if (flushing == 2) break;
        if (flushing) { /* decoder drained: flush resampler tail */
            size_t need = used + 8192u * och * 2; if (need <= cap || (buf = realloc(buf, need))) { if (need > cap) cap = need; uint8_t *dst = buf + used; int n = swr_convert(swr, &dst, 8192, NULL, 0); if (n > 0) used += (size_t)n * och * 2; }
            break;
        }
    }
    if (used > 0) { *out = buf; *len = (uint32_t)used; *ch = och; *rate = rt; buf = NULL; ok = 1;
        fprintf(stderr, "  [ffv] audio %s %dch %dHz %.1fs\n", dec->name, och, rt, (double)used / (och * 2.0 * rt)); }
done:
    free(buf);
    av_channel_layout_uninit(&olay);
    if (swr) swr_free(&swr);
    if (af) av_frame_free(&af);
    if (ap) av_packet_free(&ap);
    if (acc) avcodec_free_context(&acc);
    if (afc) avformat_close_input(&afc);
    return ok;
}
#endif
