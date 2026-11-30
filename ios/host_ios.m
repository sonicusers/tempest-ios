// iOS shell for the Tempest HLE runner: UIKit view + touch input, AVFoundation audio/video, game launcher thread.
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#include <math.h>
#include <stdlib.h>
#include "host.h"

extern int tmu_main(int argc, char **argv);
extern const uint32_t *tmu_framebuffer(int *seq);
extern void tmu_input_mouse(int x, int y, int down);
extern void tmu_input_key_tap(int vk, int polls);
extern void tmu_input_key(int vk, int down);
extern void tmu_set_cd(int n);
extern int tmu_get_cd(void);
extern void tmu_set_speed(int n);
extern int tmu_get_speed(void);
extern void tmu_request_dump(void);
extern int tmu_game_vol_db100;
extern void tmu_status(int *frame, int *halted, unsigned long long *icount, unsigned *eip);
static UILabel *gHud;

#pragma mark - audio

static dispatch_queue_t gAudioQ;
static NSMutableDictionary<NSNumber *, AVAudioPlayer *> *gMusic;   // one player per DirectShow graph id
static NSMutableDictionary<NSNumber *, NSNumber *> *gMusicGain;   // per graph id: linear gain from the game's put_Volume (touched on gAudioQ only)
static BOOL music_any_playing(void) { for (AVAudioPlayer *p in [gMusic allValues]) if (p.isPlaying) return YES; return NO; }
static NSMutableDictionary<NSNumber *, AVAudioPlayer *> *gSfx;

static void audio_activate(void) {
    AVAudioSession *s = [AVAudioSession sharedInstance];
    NSError *e = nil;
    if (![s setCategory:AVAudioSessionCategoryPlayback error:&e]) NSLog(@"audio category error: %@", e);
    e = nil;
    if (![s setActive:YES error:&e]) NSLog(@"audio activate error: %@", e);
    else NSLog(@"audio session active, outputVolume=%.2f", s.outputVolume);
}
static void audio_init(void) {
    gAudioQ = dispatch_queue_create("tmu.audio", DISPATCH_QUEUE_SERIAL);
    gSfx = [NSMutableDictionary new]; gMusic = [NSMutableDictionary new];
    audio_activate();
    [[NSNotificationCenter defaultCenter] addObserverForName:AVAudioSessionInterruptionNotification object:nil queue:nil usingBlock:^(NSNotification *n) {
        if ([n.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue] == AVAudioSessionInterruptionTypeEnded) {
            audio_activate();
            dispatch_async(gAudioQ, ^{ for (AVAudioPlayer *p in [gMusic allValues]) [p play]; });
        }
    }];
}

/* Battle detection for SKIP: the game plays its battle themes as tbm\\BT01..BT07.zmp. A battle is "on" while one of those is playing
 * (a stop of one graph while another BT graph runs, or a brief pause/resume gap, does not end it). */
static NSMutableSet<NSNumber *> *gBtIds; static double gBtLast;
static BOOL name_is_battle(NSString *n) {
    if (n.length < 3) return NO; NSString *u = n.uppercaseString;
    return [u hasPrefix:@"BT"] && [u characterAtIndex:2] >= '0' && [u characterAtIndex:2] <= '9';
}
static BOOL battle_active(void) {
    @synchronized ([NSObject class]) { return gBtIds.count > 0 || (CACurrentMediaTime() - gBtLast) < 1.5; }
}
void host_music_play(int id, const char *path, int64_t dur, int64_t start) {
    NSString *p = [NSString stringWithUTF8String:path];
    @synchronized ([NSObject class]) {
        if (!gBtIds) gBtIds = [NSMutableSet set];
        if (name_is_battle(p.lastPathComponent)) { [gBtIds addObject:@(id)]; gBtLast = CACurrentMediaTime(); }
        else { [gBtIds removeAllObjects]; gBtLast = 0; }       // any other track starting = the battle theme is over
    }
    dispatch_async(gAudioQ, ^{
        [gMusic[@(id)] stop]; [gMusic removeObjectForKey:@(id)];
        NSError *e = nil;
        NSData *d = [NSData dataWithContentsOfFile:p options:0 error:&e];
        AVAudioPlayer *pl = d ? [[AVAudioPlayer alloc] initWithData:d fileTypeHint:AVFileTypeWAVE error:&e] : nil;
        if (!pl) { NSLog(@"music open failed (%@): %@", p.lastPathComponent, e); return; }
        pl.volume = gMusicGain[@(id)] ? gMusicGain[@(id)].floatValue : 1.0f; gMusic[@(id)] = pl;
        if (start > 0) pl.currentTime = (NSTimeInterval)start / 1e7;
        BOOL pre = [pl prepareToPlay], ok = [pl play];
        NSLog(@"music#%d %@: prepare=%d play=%d duration=%.1fs from=%.1fs phone-vol=%.2f", id, p.lastPathComponent, pre, ok, pl.duration, (double)start / 1e7, [AVAudioSession sharedInstance].outputVolume);
    });
}
static float db100_to_gain(int v) { if (v >= 0) return 1.0f; if (v <= -9000) return 0.0f; return powf(10.0f, (float)v / 2000.0f); }
void host_music_volume(int id, int vol_db100) {
    float g = db100_to_gain(vol_db100);
    dispatch_async(gAudioQ, ^{
        if (!gMusicGain) gMusicGain = [NSMutableDictionary dictionary];
        gMusicGain[@(id)] = @(g); AVAudioPlayer *p = gMusic[@(id)]; if (p) p.volume = g; });
}
void host_music_stop(int id) {
    @synchronized ([NSObject class]) { if ([gBtIds containsObject:@(id)]) { [gBtIds removeObject:@(id)]; gBtLast = CACurrentMediaTime(); } }
    dispatch_async(gAudioQ, ^{ NSLog(@"music#%d stop", id); [gMusic[@(id)] stop]; [gMusic removeObjectForKey:@(id)]; }); }

static NSData *make_wav(const uint8_t *pcm, uint32_t len, int ch, int rate, int bits) {
    NSMutableData *d = [NSMutableData dataWithCapacity:44 + len];
    uint32_t riff = 36 + len, fmtLen = 16, srate = (uint32_t)rate, brate = (uint32_t)(rate * ch * (bits / 8)), dl = len;
    uint16_t tag = 1, c = (uint16_t)ch, ba = (uint16_t)(ch * (bits / 8)), b = (uint16_t)bits;
    [d appendBytes:"RIFF" length:4]; [d appendBytes:&riff length:4]; [d appendBytes:"WAVEfmt " length:8]; [d appendBytes:&fmtLen length:4];
    [d appendBytes:&tag length:2]; [d appendBytes:&c length:2]; [d appendBytes:&srate length:4]; [d appendBytes:&brate length:4];
    [d appendBytes:&ba length:2]; [d appendBytes:&b length:2]; [d appendBytes:"data" length:4]; [d appendBytes:&dl length:4];
    [d appendBytes:pcm length:len];
    return d;
}
void host_sfx_play(uint32_t id, const uint8_t *pcm, uint32_t len, int ch, int rate, int bits, int loop, int vol_db100) {
    if (!len || ch < 1 || rate < 1000) return;
    NSData *wav = make_wav(pcm, len, ch, rate, bits);   // copy now: guest memory may change
    float gain = powf(10.0f, (float)vol_db100 / 2000.0f); if (gain > 1.0f) gain = 1.0f;
    dispatch_async(gAudioQ, ^{
        for (NSNumber *k in [gSfx allKeys]) if (![gSfx[k] isPlaying] && k.unsignedIntValue != id) [gSfx removeObjectForKey:k];
        [gSfx[@(id)] stop];
        NSError *e = nil;
        AVAudioPlayer *pl = [[AVAudioPlayer alloc] initWithData:wav fileTypeHint:AVFileTypeWAVE error:&e];
        if (!pl) { NSLog(@"sfx open failed: %@", e); return; }
        pl.volume = gain; pl.numberOfLoops = loop ? -1 : 0; gSfx[@(id)] = pl;
        BOOL ok = [pl play];
        static int nlog = 0; if (nlog++ < 40) NSLog(@"sfx id=%u %uB %dch %dHz %dbit loop=%d gain=%.3f -> play=%d dur=%.2fs", id, (unsigned)wav.length, ch, rate, bits, loop, gain, ok, pl.duration);
    });
}
void host_sfx_stop(uint32_t id) { dispatch_async(gAudioQ, ^{ [gSfx[@(id)] stop]; [gSfx removeObjectForKey:@(id)]; }); }

#pragma mark - video (expects <file>.mp4 next to each original .zmp video; see tools/convert_videos.py)

static AVAssetReader *gVReader;
static AVAssetReaderTrackOutput *gVOut;
#ifdef TMU_FFMPEG
extern int ffv_open(const char *path, int *w, int *h, double *fps);
extern int ffv_read(uint16_t *dst, int w, int h);
extern void ffv_close(void);
static int gFfv = 0;   /* 1 while the current video is decoded directly from the .zmp by FFmpeg */
extern int ffv_audio(const char *path, uint8_t **out, uint32_t *len, int *ch, int *rate);
extern void ffv_audio_free(uint8_t *p);
#endif
static AVAudioPlayer *gVAud;   /* soundtrack of the video that is currently playing */
static int gVAudGen;           /* bumped on every start/stop so stale watchdogs exit */
static volatile double gLastVRead;
static NSObject *gVAudLock;
static void video_audio_stop(void) { @synchronized (gVAudLock ?: (gVAudLock = [NSObject new])) { gVAudGen++; [gVAud stop]; gVAud = nil; } }
/* Skipping makes the game simply stop calling for frames; if no frame was read for a while, stop the sound too. */
static void video_audio_watch(int gen) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), gAudioQ, ^{
        if (gen != gVAudGen || !gVAud) return;
        if (CACurrentMediaTime() - gLastVRead > 1.0) { NSLog(@"video audio: no frames requested for 1s, stopping (video skipped)"); video_audio_stop(); return; }
        video_audio_watch(gen);
    });
}
static void video_audio_start(AVAudioPlayer *pl) {
    video_audio_stop(); if (!pl) return;
    pl.volume = 1.0f; [pl prepareToPlay];
    int gen;
    @synchronized (gVAudLock) { gVAud = pl; gen = ++gVAudGen; }
    gLastVRead = CACurrentMediaTime() + 1.5;   /* grace: the first frame may be requested a moment after open */
    NSLog(@"video audio play=%d duration=%.1fs", [pl play], pl.duration);
    video_audio_watch(gen);
}

static volatile int gVideoPlaying;   /* set on a successful open, cleared on close */
static void video_mark_open(void) { gVideoPlaying = 1; gLastVRead = CACurrentMediaTime() + 1.5; }
/* "Playing" only while the game keeps pulling frames, so a stale flag can never block touches during normal play. */
static BOOL video_is_playing(void) { return gVideoPlaying && (CACurrentMediaTime() - gLastVRead) < 3.0; }   /* 3 s: long/large videos (prolo.ZMP) can pull frames slowly; a real end/skip clears gVideoPlaying immediately */

int host_video_open(const char *path, int *w, int *h, double *fps) {
    @autoreleasepool {
        NSString *mp4 = [[NSString stringWithUTF8String:path] stringByAppendingString:@".mp4"];
        if (![[NSFileManager defaultManager] fileExistsAtPath:mp4]) {
#ifdef TMU_FFMPEG
            gFfv = ffv_open(path, w, h, fps);      /* no converted mp4: decode the original .zmp (Indeo 5 AVI) directly */
            if (gFfv) {
                uint8_t *pcm = NULL; uint32_t plen = 0; int pch = 0, prate = 0;
                if (ffv_audio(path, &pcm, &plen, &pch, &prate)) {
                    NSData *wav = make_wav(pcm, plen, pch, prate, 16); ffv_audio_free(pcm);
                    NSError *ae = nil; AVAudioPlayer *pl = [[AVAudioPlayer alloc] initWithData:wav fileTypeHint:AVFileTypeWAVE error:&ae];
                    if (pl) video_audio_start(pl); else NSLog(@"video audio open failed: %@", ae);
                } else NSLog(@"video has no playable audio: %s", path);
                video_mark_open();
                return 1;
            }
#endif
            NSLog(@"no converted video for %s", path); return 0;
        }
        AVURLAsset *a = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:mp4] options:nil];
        AVAssetTrack *t = [[a tracksWithMediaType:AVMediaTypeVideo] firstObject];
        if (!t) return 0;
        NSError *e = nil;
        gVReader = [[AVAssetReader alloc] initWithAsset:a error:&e];
        if (!gVReader) return 0;
        gVOut = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:t outputSettings:@{ (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA) }];
        [gVReader addOutput:gVOut];
        if (![gVReader startReading]) { gVReader = nil; gVOut = nil; return 0; }
        { NSError *ae = nil; AVAudioPlayer *pl = [[AVAudioPlayer alloc] initWithContentsOfURL:[NSURL fileURLWithPath:mp4] error:&ae]; if (pl) video_audio_start(pl); }   /* AAC track of the converted mp4 */
        CGSize sz = t.naturalSize; *w = (int)sz.width; *h = (int)sz.height; *fps = t.nominalFrameRate > 1 ? t.nominalFrameRate : 15.0;
        video_mark_open();
        return 1;
    }
}
int host_video_read(uint16_t *dst, int w, int h) {
    gLastVRead = CACurrentMediaTime();
    @autoreleasepool {
#ifdef TMU_FFMPEG
        if (gFfv) return ffv_read(dst, w, h);
#endif
        if (!gVOut) return 0;
        CMSampleBufferRef sb = [gVOut copyNextSampleBuffer];
        if (!sb) return 0;
        CVImageBufferRef ib = CMSampleBufferGetImageBuffer(sb);
        CVPixelBufferLockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
        const uint8_t *base = CVPixelBufferGetBaseAddress(ib);
        size_t bpr = CVPixelBufferGetBytesPerRow(ib), bw = CVPixelBufferGetWidth(ib), bh = CVPixelBufferGetHeight(ib);
        for (int y = 0; y < h && (size_t)y < bh; y++) {
            const uint8_t *row = base + (size_t)y * bpr; uint16_t *o = dst + (size_t)y * w;
            for (int x = 0; x < w && (size_t)x < bw; x++) {
                uint8_t b = row[x * 4], g = row[x * 4 + 1], r = row[x * 4 + 2];
                o[x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
            }
        }
        CVPixelBufferUnlockBaseAddress(ib, kCVPixelBufferLock_ReadOnly);
        CFRelease(sb);
        return 1;
    }
}
void host_video_close(void) {
    NSLog(@"video close -> stop video audio");
    gVideoPlaying = 0;
    video_audio_stop();
#ifdef TMU_FFMPEG
    if (gFfv) { ffv_close(); gFfv = 0; }
#endif
    [gVReader cancelReading]; gVReader = nil; gVOut = nil; }

#pragma mark - game view

static void release_buf(void *info, const void *data, size_t size) { free((void *)data); }

static volatile BOOL gSkipMode;   // SKIP button: when ON the game auto-clicks the dialogue box by itself (touching the screen pauses it)

@interface GameView : UIView
- (void)setSkipLoop:(BOOL)on;
@end
@implementation GameView {
    CGColorSpaceRef _cs; int _lastSeq; CADisplayLink *_link; int _press; BOOL _swallow; CGPoint _lastPt; NSTimer *_autoTimer; int _autoGen; BOOL _autoVideo; BOOL _held; int _acPhase, _acF0; double _acT0; int _fingers; BOOL _two;   // _swallow: touch started during a video; keep it away from the game
}
- (instancetype)initWithFrame:(CGRect)f {
    self = [super initWithFrame:f];
    self.backgroundColor = [UIColor blackColor];
    self.multipleTouchEnabled = YES;   // two-finger tap = right click
    self.layer.contentsGravity = kCAGravityResizeAspect;
    self.layer.magnificationFilter = kCAFilterNearest;
    _cs = CGColorSpaceCreateDeviceRGB();
    _link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
    _link.preferredFramesPerSecond = 30;
    [_link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
    return self;
}
- (void)tick:(CADisplayLink *)l {
    static int ticks = 0; static unsigned long long lastIc = 0;
    if (++ticks % 30 == 0 && gHud) {
        int fr, hl; unsigned long long ic; unsigned eip; tmu_status(&fr, &hl, &ic, &eip);
        gHud.text = [NSString stringWithFormat:@" frame %d  %.1f Minstr/s  eip %08x  vm:%@  bgm:%@ phone-vol:%.2f game-vol:%.0f%% ", fr, (double)(ic - lastIc) / 1e6, eip, hl ? @"STOPPED" : @"running", music_any_playing() ? @"on" : @"off", [AVAudioSession sharedInstance].outputVolume, 100.0 * fmin(1.0, pow(10.0, tmu_game_vol_db100 / 2000.0))];
        { static int nStatus = 0; if (++nStatus % 10 == 1)   // the HUD numbers go to the log every ~10 s instead
            fprintf(stderr, "  [status] frame=%d %.1f Minstr/s eip=%08x vm=%s bgm=%s phone-vol=%.2f game-vol=%.0f%%\n", fr, (double)(ic - lastIc) / 1e6, eip, hl ? "STOPPED" : "running", music_any_playing() ? "on" : "off", [AVAudioSession sharedInstance].outputVolume, 100.0 * fmin(1.0, pow(10.0, tmu_game_vol_db100 / 2000.0))); }
        {   // watchdog: the engine burns CPU but nothing is drawn for 3 seconds -> write a state dump to the log
            static int wdFr = -1, stale = 0; static unsigned long long wdIc = 0;
            if (!hl && fr == wdFr && (ic - wdIc) > 50000000ULL) { if (++stale == 3) { tmu_request_dump(); gHud.text = [gHud.text stringByAppendingString:@" HANG? dump->log "]; } } else stale = 0;
            wdFr = fr; wdIc = ic;
        }
        lastIc = ic;
    }
    int seq; const uint32_t *fb = tmu_framebuffer(&seq);
    if (seq == _lastSeq || seq == 0) return;
    _lastSeq = seq;
    size_t n = 640 * 480 * 4; uint32_t *copy = malloc(n); memcpy(copy, fb, n);
    CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, copy, n, release_buf);
    CGImageRef img = CGImageCreate(640, 480, 8, 32, 640 * 4, _cs, kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, dp, NULL, false, kCGRenderingIntentDefault);
    self.layer.contents = (__bridge id)img;
    CGImageRelease(img); CGDataProviderRelease(dp);
}
- (void)holdTriggered {   // finger held ~0.45s
    BOOL vid = video_is_playing();
    NSLog(@"hold: video=%d skipMode=%d", vid, (int)gSkipMode);
    fprintf(stderr, "  [hold] video=%d (open=%d, last frame read %.2fs ago) skipMode=%d\n", (int)vid, (int)gVideoPlaying, CACurrentMediaTime() - gLastVRead, (int)gSkipMode);
    if (vid) { tmu_video_skip(); tmu_input_key_tap(27, 8); _autoVideo = YES; [self startAutoClick]; }   // video: ESC + clicks, stops by itself when the video ends
    else if (gSkipMode && !battle_active()) { _autoVideo = NO; [self startAutoClick]; }                   // SKIP ON: hold = keep clicking (dialogue)
}
/* Auto clicks are paced by the game's own frame counter, so they are seen even when the emulated game runs slowly:
 * the button stays up for >= 2 game frames, then down for >= 2 game frames, and so on. */
- (void)startAutoClick {
    [self stopAutoClick];
    int gen = ++_autoGen; __weak GameView *ws = self;
    int fr = 0, hl = 0; unsigned long long ic = 0; unsigned eip = 0; tmu_status(&fr, &hl, &ic, &eip);
    _acPhase = 1; _acF0 = fr; _acT0 = CACurrentMediaTime();        // the finger is down right now
    NSLog(@"auto click start (video=%d) frame=%d", (int)_autoVideo, fr);
    _autoTimer = [NSTimer timerWithTimeInterval:0.02 repeats:YES block:^(NSTimer *t) {
        GameView *sv = ws; if (!sv || gen != sv->_autoGen) { [t invalidate]; return; }
        CGPoint p = sv->_lastPt;
        if (sv->_autoVideo) {
            if (!video_is_playing()) {                               // the video is over: stop here so no click leaks into the next screen
                NSLog(@"auto click: video ended, stop");
                [sv stopAutoClick]; sv->_swallow = YES; tmu_input_mouse((int)p.x, (int)p.y, 0); return;
            }
            tmu_video_skip(); tmu_input_key_tap(27, 8);
        }
        int f = 0, h = 0; unsigned long long i2 = 0; unsigned e2 = 0; tmu_status(&f, &h, &i2, &e2);
        double now = CACurrentMediaTime();
        if (now - sv->_acT0 > 0.08 && (f >= sv->_acF0 + 2 || now - sv->_acT0 > 0.5)) {
            sv->_acPhase = !sv->_acPhase; sv->_acF0 = f; sv->_acT0 = now;
            tmu_input_mouse((int)p.x, (int)p.y, sv->_acPhase);       // phase 1 = pressed, 0 = released
            { static int nlog = 0; if (nlog++ < 300) fprintf(stderr, "  [autoclick] phase=%d game-frame=%d at (%d,%d) video=%d\n", sv->_acPhase, f, (int)p.x, (int)p.y, (int)sv->_autoVideo); }
        }
    }];
    [[NSRunLoop mainRunLoop] addTimer:_autoTimer forMode:NSRunLoopCommonModes];
}
- (void)stopAutoClick { _autoGen++; [_autoTimer invalidate]; _autoTimer = nil; }
/* SKIP ON: clicks by itself (no finger needed) at the dialogue box until SKIP is switched off. A finger on the screen pauses it
 * (normal touch / hold behaviour applies) and it resumes shortly after the finger is lifted. It also skips videos. */
- (void)startAutoSkip {
    [self stopAutoClick];
    int gen = ++_autoGen; __weak GameView *ws = self;
    int fr = 0, hl = 0; unsigned long long ic = 0; unsigned eip = 0; tmu_status(&fr, &hl, &ic, &eip);
    _acPhase = 0; _acF0 = fr; _acT0 = CACurrentMediaTime();
    fprintf(stderr, "  [autoskip] start frame=%d\n", fr);
    _autoTimer = [NSTimer timerWithTimeInterval:0.02 repeats:YES block:^(NSTimer *t) {
        GameView *sv = ws; if (!sv || gen != sv->_autoGen || !gSkipMode) { [t invalidate]; return; }
        BOOL bt = battle_active();                                    // no auto-skip during battles
        { static BOOL lastBt = NO; if (bt != lastBt) { lastBt = bt; fprintf(stderr, "  [autoskip] battle=%d -> auto-skip %s\n", (int)bt, bt ? "paused" : "running"); } }
        if (bt) { if (sv->_acPhase) { sv->_acPhase = 0; tmu_input_mouse(320, 420, 0); } return; }
        if (video_is_playing()) { tmu_video_skip(); tmu_input_key_tap(27, 8); }
        int f = 0, h = 0; unsigned long long i2 = 0; unsigned e2 = 0; tmu_status(&f, &h, &i2, &e2);
        double now = CACurrentMediaTime();
        if (now - sv->_acT0 > 0.08 && (f >= sv->_acF0 + 2 || now - sv->_acT0 > 0.5)) {
            sv->_acPhase = !sv->_acPhase; sv->_acF0 = f; sv->_acT0 = now;
            tmu_input_mouse(320, 420, sv->_acPhase);                  // phase 1 = pressed, 0 = released
            { static int nlog = 0; if (nlog++ < 300) fprintf(stderr, "  [autoskip] phase=%d game-frame=%d\n", sv->_acPhase, f); }
        }
    }];
    [[NSRunLoop mainRunLoop] addTimer:_autoTimer forMode:NSRunLoopCommonModes];
}
- (void)setSkipLoop:(BOOL)on {
    if (on) { if (_fingers == 0) [self startAutoSkip]; }
    else { [self stopAutoClick]; tmu_input_mouse(320, 420, 0); }
}
- (void)resumeAutoSkipSoon {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (gSkipMode && self->_fingers == 0 && !self->_autoTimer) [self startAutoSkip]; });
}
- (CGPoint)gamePoint:(UITouch *)t {
    CGPoint p = [t locationInView:self]; CGSize s = self.bounds.size;
    CGFloat sc = MIN(s.width / 640.0, s.height / 480.0), w = 640 * sc, h = 480 * sc, ox = (s.width - w) / 2, oy = (s.height - h) / 2;
    CGFloat x = (p.x - ox) / sc, y = (p.y - oy) / sc;
    return CGPointMake(MAX(0, MIN(639, x)), MAX(0, MIN(479, y)));
}
- (CGPoint)centerOf:(NSSet<UITouch *> *)ts {
    CGFloat x = 0, y = 0; int n = 0;
    for (UITouch *t in ts) { CGPoint q = [self gamePoint:t]; x += q.x; y += q.y; n++; }
    return n ? CGPointMake(x / n, y / n) : _lastPt;
}
/* Right mouse button (VK_RBUTTON = 2): the game polls it like the left one. Held until the game has seen >= 2 frames. */
- (void)rightClickAt:(CGPoint)p {
    NSLog(@"right click (two-finger tap)");
    tmu_input_mouse((int)p.x, (int)p.y, 0);
    tmu_input_key(2, 1);
    int fr = 0, hl = 0; unsigned long long ic = 0; unsigned eip = 0; tmu_status(&fr, &hl, &ic, &eip);
    double t0 = CACurrentMediaTime(); int f0 = fr;
    NSTimer *tm = [NSTimer timerWithTimeInterval:0.02 repeats:YES block:^(NSTimer *t) {
        int f = 0, h = 0; unsigned long long i2 = 0; unsigned e2 = 0; tmu_status(&f, &h, &i2, &e2);
        double now = CACurrentMediaTime();
        if (now - t0 > 0.1 && (f >= f0 + 2 || now - t0 > 0.5)) { tmu_input_key(2, 0); [t invalidate]; }
    }];
    [[NSRunLoop mainRunLoop] addTimer:tm forMode:NSRunLoopCommonModes];
}
- (void)touchesBegan:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {
    _fingers += (int)ts.count;
    BOOL wasAuto = (_autoTimer != nil);
    [self stopAutoClick];
    if (wasAuto && gSkipMode) tmu_input_mouse(320, 420, 0);   // let go of the auto-skip click before the real touch starts
    if (_fingers >= 2) {                                   // a second finger lands: this is a right click, not a left click
        _two = YES; _held = NO; _press++;                  // _press++ cancels the pending left press and the hold timer
        CGPoint c = [self centerOf:[e touchesForView:self]]; _lastPt = c;
        [self rightClickAt:c];
        return;
    }
    _two = NO; _swallow = NO; _press++; _held = YES; int tok = _press;
    CGPoint p = [self gamePoint:ts.anyObject]; _lastPt = p;
    // The left press is delayed ~70 ms so that a two-finger tap never sends a stray left click first.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 70 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (self->_held && !self->_two && tok == self->_press) tmu_input_mouse((int)self->_lastPt.x, (int)self->_lastPt.y, 1); });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 450 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ if (self->_held && tok == self->_press) [self holdTriggered]; });
}
- (void)touchesMoved:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {
    if (_swallow || _two) return;
    CGPoint p = [self gamePoint:ts.anyObject]; _lastPt = p; tmu_input_mouse((int)p.x, (int)p.y, 1);
}
- (void)releaseTouches:(NSSet<UITouch *> *)ts {
    _held = NO; [self stopAutoClick];
    if (_swallow) { _swallow = NO; return; }
    CGPoint p = [self gamePoint:ts.anyObject]; int token = _press;
    tmu_input_mouse((int)p.x, (int)p.y, 1);          // keep the button down briefly so the game's per-frame polling sees it
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 90 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ if (token == self->_press) tmu_input_mouse((int)p.x, (int)p.y, 0); });
}
- (void)fingersUp:(NSSet<UITouch *> *)ts {
    _fingers -= (int)ts.count; if (_fingers < 0) _fingers = 0;
    if (_two) { _held = NO; [self stopAutoClick]; if (_fingers == 0) _two = NO; if (gSkipMode && _fingers == 0) [self resumeAutoSkipSoon]; return; }   // end of a two-finger gesture: no left click
    [self releaseTouches:ts];
    if (gSkipMode && _fingers == 0) [self resumeAutoSkipSoon];
}
- (void)touchesEnded:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e { [self fingersUp:ts]; }
- (void)touchesCancelled:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e { [self fingersUp:ts]; }
@end

#pragma mark - app

@interface GameVC : UIViewController
@property (nonatomic, strong) UIButton *cdButton;
@end
@implementation GameVC
- (UIButton *)makeButton:(NSString *)title x:(CGFloat)x action:(SEL)sel {
    UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:title forState:UIControlStateNormal]; [b setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    b.backgroundColor = [UIColor colorWithWhite:0 alpha:0.45]; b.layer.cornerRadius = 8; b.titleLabel.font = [UIFont boldSystemFontOfSize:14];
    b.frame = CGRectMake(x, 0, 64, 34); b.autoresizingMask = UIViewAutoresizingFlexibleLeftMargin | UIViewAutoresizingFlexibleBottomMargin;
    [b addTarget:self action:sel forControlEvents:UIControlEventTouchUpInside];
    return b;
}
- (void)loadView { self.view = [[GameView alloc] initWithFrame:[UIScreen mainScreen].bounds]; }
- (void)viewDidLoad {
    [super viewDidLoad];
    CGFloat w = self.view.bounds.size.width;
    UIButton *esc = [self makeButton:@"ESC" x:w - 140 action:@selector(onEsc)];
    UIButton *dump = [self makeButton:@"DUMP" x:w - 210 action:@selector(onDump)];
    UIButton *skip = [self makeButton:@"SKIP" x:w - 280 action:@selector(onSkip:)];
    UIButton *spd = [self makeButton:@"×1" x:w - 350 action:@selector(onSpeed:)];
    self.cdButton = [self makeButton:[NSString stringWithFormat:@"CD%d", tmu_get_cd()] x:w - 70 action:@selector(onCD)];
    gHud = [[UILabel alloc] initWithFrame:CGRectMake(8, 8, 560, 18)];
    gHud.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightRegular]; gHud.textColor = [UIColor whiteColor];
    gHud.backgroundColor = [UIColor colorWithWhite:0 alpha:0.4]; gHud.userInteractionEnabled = NO; gHud.hidden = YES; [self.view addSubview:gHud];   // status text is not shown during play (still updated for the watchdog); engine exit unhides it
    for (UIButton *b in @[spd, skip, dump, esc, self.cdButton]) { CGRect f = b.frame; f.origin.y = 8; b.frame = f; [self.view addSubview:b]; }
}
- (void)onEsc { tmu_input_key_tap(27, 8); }
- (void)onSpeed:(UIButton *)b {   // turbo: game clock runs 1x -> 2x -> 4x -> 8x -> 1x
    int n = tmu_get_speed(); n = n >= 8 ? 1 : n * 2; tmu_set_speed(n); NSLog(@"speed x%d", n);
    [b setTitle:[NSString stringWithFormat:@"×%d", n] forState:UIControlStateNormal];
    b.backgroundColor = n > 1 ? [UIColor colorWithRed:0.85 green:0.40 blue:0.05 alpha:0.9] : [UIColor colorWithWhite:0 alpha:0.45];
}
- (void)onSkip:(UIButton *)b {
    gSkipMode = !gSkipMode; NSLog(@"SKIP mode %d", (int)gSkipMode);
    [b setTitle:gSkipMode ? @"SKIP✓" : @"SKIP" forState:UIControlStateNormal];
    b.backgroundColor = gSkipMode ? [UIColor colorWithRed:0.10 green:0.45 blue:0.90 alpha:0.85] : [UIColor colorWithWhite:0 alpha:0.45];
    [(GameView *)self.view setSkipLoop:gSkipMode];
}
- (void)onDump { tmu_request_dump(); }
- (void)onCD { tmu_set_cd((tmu_get_cd() % 4) + 1); [self.cdButton setTitle:[NSString stringWithFormat:@"CD%d", tmu_get_cd()] forState:UIControlStateNormal]; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskLandscape; }
- (BOOL)prefersStatusBarHidden { return YES; }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }
@end

static NSString *FindGameRoot(void) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    NSMutableArray *cands = [NSMutableArray arrayWithObject:docs];
    for (NSString *n in [fm contentsOfDirectoryAtPath:docs error:nil]) {
        NSString *p = [docs stringByAppendingPathComponent:n]; BOOL d = NO;
        if ([fm fileExistsAtPath:p isDirectory:&d] && d) {
            [cands addObject:p];
            for (NSString *n2 in [fm contentsOfDirectoryAtPath:p error:nil]) {
                NSString *p2 = [p stringByAppendingPathComponent:n2]; BOOL d2 = NO;
                if ([fm fileExistsAtPath:p2 isDirectory:&d2] && d2) [cands addObject:p2];
            }
        }
    }
    for (NSString *c in cands)
        for (NSString *f in [fm contentsOfDirectoryAtPath:c error:nil])
            if ([f caseInsensitiveCompare:@"dllmain.dll"] == NSOrderedSame) return c;
    return nil;
}

static void HandleUncaught(NSException *e) { fprintf(stderr, "UNCAUGHT EXCEPTION: %s\n%s\n", e.description.UTF8String, e.callStackSymbols.description.UTF8String); fflush(stderr); }

#pragma mark - launcher

// dllmain.dll이 들어 있는 폴더를 찾는다 (선택한 폴더 자체, 없으면 한 단계 아래 폴더까지)
static NSString *RootInDir(NSString *dir) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSMutableArray *cands = [NSMutableArray arrayWithObject:dir];
    for (NSString *n in [fm contentsOfDirectoryAtPath:dir error:nil]) {
        NSString *p = [dir stringByAppendingPathComponent:n]; BOOL d = NO;
        if ([fm fileExistsAtPath:p isDirectory:&d] && d) [cands addObject:p];
    }
    for (NSString *c in cands)
        for (NSString *f in [fm contentsOfDirectoryAtPath:c error:nil])
            if ([f caseInsensitiveCompare:@"dllmain.dll"] == NSOrderedSame) return c;
    return nil;
}

static NSString *const kFolderBookmarkKey = @"gameFolderBookmark";

// '게임 폴더 선택...'으로 고른 폴더(북마크)가 우선, 없으면 예전처럼 Documents 아래에서 자동 탐색
static NSString *CurrentGameRoot(void) {
    NSData *bm = [[NSUserDefaults standardUserDefaults] dataForKey:kFolderBookmarkKey];
    if (bm) {
        BOOL stale = NO; NSError *err = nil;
        NSURL *u = [NSURL URLByResolvingBookmarkData:bm options:0 relativeToURL:nil bookmarkDataIsStale:&stale error:&err];
        if (u) { [u startAccessingSecurityScopedResource]; NSString *r = RootInDir(u.path); if (r) return r; }
    }
    return FindGameRoot();
}

static void StartGame(UIWindow *w, NSString *root) {
    w.rootViewController = [GameVC new];
    char *r = strdup(root.fileSystemRepresentation);
    NSThread *t = [[NSThread alloc] initWithBlock:^{ char *argv[2] = { "tmu", r }; int rc = tmu_main(2, argv); fprintf(stderr, "tmu_main exited: %d\n", rc); dispatch_async(dispatch_get_main_queue(), ^{ gHud.hidden = NO; gHud.text = [NSString stringWithFormat:@" 엔진 종료 rc=%d - tmu_log.txt 확인 ", rc]; }); }];
    t.stackSize = 16 << 20; t.name = @"tempest-vm"; [t start];
}

@interface LauncherVC : UIViewController <UIDocumentPickerDelegate>
@property (nonatomic, strong) UILabel *folderLabel;
@property (nonatomic, strong) UIImageView *bg;
@property (nonatomic, copy) NSString *root;
@end
@implementation LauncherVC
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor colorWithWhite:0.80 alpha:1];
    UIImageView *bg = self.bg = [[UIImageView alloc] initWithFrame:self.view.bounds];
    NSString *bgPath = [[NSBundle mainBundle] pathForResource:@"launch_bg" ofType:@"jpg"];
    if (bgPath) bg.image = [UIImage imageWithContentsOfFile:bgPath];
    bg.contentMode = UIViewContentModeScaleToFill;   // 크기/위치는 viewDidLayoutSubviews에서 비율을 지켜 계산
    [self.view addSubview:bg];

    UIView *panel = [UIView new]; panel.translatesAutoresizingMaskIntoConstraints = NO;
    panel.backgroundColor = [UIColor colorWithWhite:0 alpha:0.5];   // 검은 박스 (불투명도 50%)
    panel.layer.cornerRadius = 22; panel.layer.cornerCurve = kCACornerCurveContinuous;
    [self.view addSubview:panel];

    UIButton *start = [UIButton buttonWithType:UIButtonTypeSystem];
    [start setTitle:@"템페스트 시작하기 ▶" forState:UIControlStateNormal];
    [start setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    start.titleLabel.font = [UIFont boldSystemFontOfSize:22];
    start.contentEdgeInsets = UIEdgeInsetsMake(6, 0, 6, 0);
    [start addTarget:self action:@selector(onStart) forControlEvents:UIControlEventTouchUpInside];

    UIButton *pick = [UIButton buttonWithType:UIButtonTypeSystem];
    [pick setTitle:@"게임 폴더 선택..." forState:UIControlStateNormal];
    [pick setTitleColor:[UIColor colorWithRed:0.20 green:0.72 blue:0.95 alpha:1] forState:UIControlStateNormal];
    pick.titleLabel.font = [UIFont systemFontOfSize:17];
    pick.contentEdgeInsets = UIEdgeInsetsMake(6, 0, 6, 0);
    [pick addTarget:self action:@selector(onPick) forControlEvents:UIControlEventTouchUpInside];

    self.folderLabel = [UILabel new]; self.folderLabel.font = [UIFont systemFontOfSize:12];
    self.folderLabel.textColor = [UIColor colorWithWhite:0.62 alpha:1];

    UIStackView *st = [[UIStackView alloc] initWithArrangedSubviews:@[start, pick, self.folderLabel]];
    st.axis = UILayoutConstraintAxisVertical; st.alignment = UIStackViewAlignmentLeading; st.spacing = 14;
    [st setCustomSpacing:6 afterView:pick];
    st.translatesAutoresizingMaskIntoConstraints = NO; [panel addSubview:st];

    UILayoutGuide *sa = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [panel.leadingAnchor constraintEqualToAnchor:sa.leadingAnchor constant:32],
        [panel.centerYAnchor constraintEqualToAnchor:self.view.centerYAnchor],
        [panel.widthAnchor constraintEqualToConstant:300],
        [st.topAnchor constraintEqualToAnchor:panel.topAnchor constant:20],
        [st.bottomAnchor constraintEqualToAnchor:panel.bottomAnchor constant:-20],
        [st.leadingAnchor constraintEqualToAnchor:panel.leadingAnchor constant:24],
        [st.trailingAnchor constraintEqualToAnchor:panel.trailingAnchor constant:-24],
    ]];
    self.root = CurrentGameRoot(); [self updateFolderLabel];
}
- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    UIImage *img = self.bg.image; if (!img) { self.bg.frame = self.view.bounds; return; }
    // 배경: 화면을 덮도록 비율 유지 확대. 4:3 같은 좁은 화면에서는 왼쪽(글자 없는 빈 부분)을 잘라내 그림이 잘리지 않게 한다
    CGFloat vw = self.view.bounds.size.width, vh = self.view.bounds.size.height;
    CGFloat sc = fmax(vh / img.size.height, vw / img.size.width);
    CGFloat iw = img.size.width * sc, ih = img.size.height * sc;
    CGFloat cut = fmin(fmax(600 * sc, 0), iw - vw);   // 이미지 왼쪽에서 최대 600px(원본 기준)까지 잘라냄
    self.bg.frame = CGRectMake(-cut, -(ih - vh) / 2, iw, ih);
}
- (void)updateFolderLabel {
    self.folderLabel.text = self.root ? [NSString stringWithFormat:@"폴더: %@", self.root.lastPathComponent] : @"폴더: 선택되지 않음";
}
- (void)alert:(NSString *)msg {
    UIAlertController *a = [UIAlertController alertControllerWithTitle:nil message:msg preferredStyle:UIAlertControllerStyleAlert];
    [a addAction:[UIAlertAction actionWithTitle:@"확인" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:a animated:YES completion:nil];
}
- (void)onStart {
    if (!self.root) { [self alert:@"게임 폴더를 먼저 선택해 주세요.\n(dllmain.dll이 들어 있는 폴더)"]; return; }
    StartGame(self.view.window, self.root);
}
- (void)onPick {
    UIDocumentPickerViewController *pk = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[UTTypeFolder]];
    pk.delegate = self; [self presentViewController:pk animated:YES completion:nil];
}
- (void)documentPicker:(UIDocumentPickerViewController *)c didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    NSURL *u = urls.firstObject; if (!u) return;
    [u startAccessingSecurityScopedResource];   // 게임이 도는 동안 계속 열어 둔다
    NSString *r = RootInDir(u.path);
    if (!r) { [u stopAccessingSecurityScopedResource]; [self alert:@"선택한 폴더에서 dllmain.dll을 찾지 못했습니다."]; return; }
    NSError *err = nil;
    NSData *bm = [u bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:&err];
    if (bm) [[NSUserDefaults standardUserDefaults] setObject:bm forKey:kFolderBookmarkKey];
    self.root = r; [self updateFolderLabel];
}
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskLandscape; }
- (BOOL)prefersStatusBarHidden { return YES; }
@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end
@implementation AppDelegate
- (UIInterfaceOrientationMask)application:(UIApplication *)a supportedInterfaceOrientationsForWindow:(UIWindow *)w { return UIInterfaceOrientationMaskLandscape; }
- (void)applicationDidBecomeActive:(UIApplication *)a { audio_activate(); }
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
    {   // diagnostics: everything the engine prints goes to Documents/tmu_log.txt (visible in the Files app)
        NSString *d0 = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
        freopen([d0 stringByAppendingPathComponent:@"tmu_log.txt"].fileSystemRepresentation, "w", stderr);
        setvbuf(stderr, NULL, _IOLBF, 0);
        NSSetUncaughtExceptionHandler(&HandleUncaught);
        fprintf(stderr, "Tempest iOS %s, build %s %s\n", [[[UIDevice currentDevice] systemVersion] UTF8String], __DATE__, __TIME__);
    }
    setenv("TMU_TRACE", "1", 1);                       // keep going when an unimplemented Win32 call is hit
    audio_init();
    app.idleTimerDisabled = YES;
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    [[NSFileManager defaultManager] createDirectoryAtPath:[docs stringByAppendingPathComponent:@"Tempest"] withIntermediateDirectories:YES attributes:nil error:nil];
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    self.window.rootViewController = [LauncherVC new];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class])); }
}
