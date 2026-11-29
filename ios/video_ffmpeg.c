/* Direct .zmp (Indeo 5 AVI) playback through FFmpeg's libavformat/libavcodec -- the same decoder VLC uses.
 * Compiled only when ios/build_ffmpeg.sh has produced ios/ffmpeg-ios (build.sh adds -DTMU_FFMPEG). */
#ifdef TMU_FFMPEG
#include <stdio.h>
#include <stdint.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>

static AVFormatContext *fc;
static AVCodecContext *cc;
static AVPacket *pkt;
static AVFrame *frm;
static struct SwsContext *sws;
static int vs = -1, draining = 0, eof = 0;

void ffv_close(void) {
    if (sws) { sws_freeContext(sws); sws = NULL; }
    if (frm) av_frame_free(&frm);
    if (pkt) av_packet_free(&pkt);
    if (cc) avcodec_free_context(&cc);
    if (fc) avformat_close_input(&fc);
    vs = -1; draining = 0; eof = 0;
}

int ffv_open(const char *path, int *w, int *h, double *fps) {
    ffv_close();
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
            if (rr < 0) { avcodec_send_packet(cc, NULL); draining = 1; break; }   /* flush decoder, then drain */
            if (pkt->stream_index == vs) { int sr = avcodec_send_packet(cc, pkt); av_packet_unref(pkt); if (sr >= 0 || sr == AVERROR(EAGAIN)) break; }
            else av_packet_unref(pkt);
        }
    }
}
#endif
