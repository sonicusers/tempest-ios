static void wide_to_ascii(CPU *c, uint32_t p, char *o, int n);
/* ---- DirectShow (AMMultiMediaStream) HLE: videos are "played" as an immediately finished stream ---- */
enum { IF_MMS = 5, IF_MS = 6, IF_SAMP = 7 };
static const char *MMN[] = {"QueryInterface","AddRef","Release","GetInformation","GetMediaStream","EnumMediaStreams","GetState","SetState","GetTime","GetDuration","Seek","GetEndOfStreamEventHandle","Initialize","GetFilterGraph","GetFilter","AddMediaStream","OpenFile","OpenMoniker","Render"};
static const int MMA[] = {3,1,1,3,3,3,2,2,2,2,3,2,4,2,2,5,3,4,2};
static const char *MSN[] = {"QueryInterface","AddRef","Release","GetMultiMediaStream","GetInformation","SetSameFormat","AllocateSample","CreateSharedSample","SendEndOfStream","GetFormat","SetFormat","GetDirectDraw","SetDirectDraw","CreateSample","GetTimePerFrame"};
static const int MSA[] = {3,1,1,2,3,3,3,4,2,5,3,2,2,5,2};
static const char *SPN[] = {"QueryInterface","AddRef","Release","GetMediaStream","GetSampleTimes","SetSampleTimes","Update","CompletionStatus","GetSurface","SetRect"};
static const int SPA[] = {3,1,1,2,4,3,5,3,3,2};
static uint32_t mms_obj = 0, ms_obj = 0, samp_obj = 0, video_surface = 0;
static int dshow_ready = 0;

/* ---- prototype video backend: pipe frames from ffmpeg (desktop only; iOS needs its own decoder) ---- */
typedef struct { FILE *pipe; int w, h; double fps; uint32_t next_ms; long frame; int active; } Vid;
static Vid vid = { NULL, 320, 200, 15.0, 0, 0, 0 };
volatile int tmu_video_skip_req = 0;
void tmu_video_skip(void) { tmu_video_skip_req = 1; }
static uint32_t samp_surface = 0;
static void vid_close(void) {
#ifdef TMU_IOS
    if (vid.active) host_video_close();
#else
    if (vid.pipe) { pclose(vid.pipe); vid.pipe = NULL; }
#endif
    vid.active = 0; }
static void vid_open(const char *winpath) {
    if (getenv("TMU_NOVIDEO")) { vid_close(); return; }
    char path[1100]; vid_close(); tmu_video_skip_req = 0; vid.w = 320; vid.h = 200; vid.fps = 15.0; vid.frame = 0; vid.next_ms = 0;
    if (resolve_path(winpath, path, sizeof path) != 1) { fprintf(stderr, "  [video] not found: %s\n", winpath); return; }
#ifdef TMU_IOS
    { int w = 320, h = 200; double f = 15.0; if (host_video_open(path, &w, &h, &f)) { vid.w = w; vid.h = h; vid.fps = f > 1 ? f : 15.0; vid.active = 1; } }
#else
    char cmd[1500]; snprintf(cmd, sizeof cmd, "ffprobe -v error -select_streams v:0 -show_entries stream=width,height,r_frame_rate -of csv=p=0 \"%s\" 2>/dev/null", path);
    FILE *p = popen(cmd, "r"); char line[128] = {0};
    if (p) { if (fgets(line, sizeof line, p)) { int w, h, n, dn; if (sscanf(line, "%d,%d,%d/%d", &w, &h, &n, &dn) == 4 && dn) { vid.w = w; vid.h = h; vid.fps = (double)n / dn; } } pclose(p); }
    snprintf(cmd, sizeof cmd, "ffmpeg -v error -i \"%s\" -an -f rawvideo -pix_fmt rgb565le - 2>/dev/null", path);
    vid.pipe = popen(cmd, "r");
    vid.active = vid.pipe != NULL;
#endif
    fprintf(stderr, "  [video] %s %dx%d @%.1ffps\n", path, vid.w, vid.h, vid.fps);
}
static uint32_t vid_update(CPU *c) {
    if (!vid.active) return 0x40003u;
    if (tmu_video_skip_req) { tmu_video_skip_req = 0; fprintf(stderr, "  [video] skip requested by host after %ld frames -> end of stream\n", vid.frame); vid_close(); return 0x40003u; }
    uint32_t now = now_ms();
    if (!vid.next_ms) vid.next_ms = now;
    if (!getenv("TMU_FAST") && (int32_t)(vid.next_ms - now) > 0) { uint32_t w = vid.next_ms - now; struct timespec ts = { w / 1000, (long)(w % 1000) * 1000000L }; nanosleep(&ts, NULL); }
    vid.next_ms += (uint32_t)(1000.0 / vid.fps);
    size_t n = (size_t)vid.w * vid.h * 2; static uint8_t *buf = NULL; static size_t cap = 0;
    if (cap < n) { buf = realloc(buf, n); cap = n; }
#ifdef TMU_IOS
    if (!host_video_read((uint16_t *)buf, vid.w, vid.h)) { vid_close(); return 0x40003u; }
#else
    if (fread(buf, 1, n, vid.pipe) != n) { vid_close(); return 0x40003u; }
#endif
    vid.frame++;
    if (samp_surface) { Surf *s = S(c, samp_surface); for (int y = 0; y < vid.h && y < (int)s->h; y++) { size_t rb = (size_t)vid.w * 2; if (rb > s->pitch) rb = s->pitch; memcpy(c->mem + s->buf + (size_t)y * s->pitch, buf + (size_t)y * vid.w * 2, rb); } }
    return 0;
}

static void dshow_build(CPU *c) {
    if (dshow_ready) return; dshow_ready = 1;
    static const char *names[] = {"?","IDirectDraw","IDirectDrawSurface","IDirectDrawPalette","IDirectDrawClipper","IAMMultiMediaStream","IDirectDrawMediaStream","IDirectDrawStreamSample"};
    for (int i = 0; i < 8; i++) IFN2[i] = names[i];
    vt[IF_MMS] = build_vtable(c, IF_MMS, 19, MMN, MMA, 20); vt[IF_MS] = build_vtable(c, IF_MS, 15, MSN, MSA, 16); vt[IF_SAMP] = build_vtable(c, IF_SAMP, 10, SPN, SPA, 12);
}
static uint32_t com_dshow(CPU *c, int iface, int idx) {
    uint32_t th = ARG(0);
    switch (iface) {
    case IF_MMS: switch (idx) {
        case 4: if (!ms_obj) ms_obj = obj_new(c, IF_MS, 0); m_wr32(c, ARG(2), ms_obj); return 0;
        case 12: case 15: if (idx == 15 && ARG(4)) { if (!ms_obj) ms_obj = obj_new(c, IF_MS, 0); m_wr32(c, ARG(4), ms_obj); } return 0;
        case 16: { char nb[260]; wide_to_ascii(c, ARG(1), nb, sizeof nb); fprintf(stderr, "  [DShow OpenFile] %s\n", nb); vid_open(nb); return 0; }
        case 7: fprintf(stderr, "  [DShow SetState] %u (frames shown so far: %ld)\n", ARG(1), vid.frame); if (ARG(1) == 0 && vid.active && vid.frame > 0) vid_close(); return 0;   /* STOP after playback began = skipped/ended; a STOP during setup must not kill the video */   /* IAMMultiMediaStream::SetState(STREAMSTATE_STOP): the game skipped/ended the video */
        case 6: case 8: case 11: case 13: case 14: case 18: return 0;
        case 9: if (ARG(1)) { m_wr32(c, ARG(1), 0); m_wr32(c, ARG(1) + 4, 0); } return 0;
        case 10: return 0;
    } break;
    case IF_MS: switch (idx) {
        case 9: { Surf t = {0}; t.w = vid.w; t.h = vid.h; t.bpp = 16; t.pitch = vid.w * 2; if (ARG(1)) fill_desc(c, ARG(1), &t, 0, 0); if (ARG(2)) m_wr32(c, ARG(2), 0); return 0; }
        case 13: samp_surface = ARG(1); if (!samp_obj) samp_obj = obj_new(c, IF_SAMP, 0); m_wr32(c, ARG(4), samp_obj); return 0;
        case 14: if (ARG(1)) { m_wr32(c, ARG(1), 666666); m_wr32(c, ARG(1) + 4, 0); } return 0;
        case 3: case 4: case 5: case 6: case 7: case 8: case 10: case 11: case 12: return 0;
    } break;
    case IF_SAMP: switch (idx) {
        case 6: return vid_update(c);
        case 7: return vid.active ? 0 : 0x40003u;
        case 3: case 4: case 5: case 9: return 0;
        case 8: return 0;
    } break;
    }
    { static int nlog = 0; if (nlog++ < 30) fprintf(stderr, "[DShow unimplemented] %s this=%08x args %08x %08x %08x %08x\n", cur->name, th, ARG(1), ARG(2), ARG(3), ARG(4)); }
    if (!trace_mode) c->halted = 3; return 0;
}
/* ---- DirectShow filter graph (CLSID_FilterGraph): generic logging objects, one per interface kind ---- */
#define IF_GK 8
static const char *GK_NAME[] = {"IGraphBuilder","IMediaControl","IMediaPosition","IMediaEvent","IBasicAudio","IMediaSeeking"};
static const char *GK0[] = {"QueryInterface","AddRef","Release","AddFilter","RemoveFilter","EnumFilters","FindFilterByName","ConnectDirect","Reconnect","Disconnect","SetDefaultSyncSource","Connect","Render","RenderFile","AddSourceFilter","SetLogFile","Abort","ShouldOperationContinue"};
static const int   GA0[] = {3,1,1,3,2,2,3,4,2,2,2,3,2,3,4,2,1,1};
#define DISP "QueryInterface","AddRef","Release","GetTypeInfoCount","GetTypeInfo","GetIDsOfNames","Invoke"
#define DISPA 3,1,1,2,4,6,9
static const char *GK1[] = {DISP,"Run","Pause","Stop","GetState","RenderFile","AddSourceFilter","get_FilterCollection","get_RegFilterCollection","StopWhenReady"};
static const int   GA1[] = {DISPA,1,1,1,3,2,3,2,2,1};
static const char *GK2[] = {DISP,"get_Duration","put_CurrentPosition","get_CurrentPosition","get_StopTime","put_StopTime","get_PrerollTime","put_PrerollTime","put_Rate","get_Rate","CanSeekForward","CanSeekBackward"};
static const int   GA2[] = {DISPA,2,3,2,2,3,2,3,3,2,2,2};
static const char *GK3[] = {DISP,"GetEventHandle","GetEvent","WaitForCompletion","CancelDefaultHandling","RestoreDefaultHandling","FreeEventParams","SetNotifyWindow","SetNotifyFlags","GetNotifyFlags"};
static const int   GA3[] = {DISPA,2,5,3,2,2,4,4,2,2};
static const char *GK4[] = {DISP,"put_Volume","get_Volume","put_Balance","get_Balance"};
static const int   GA4[] = {DISPA,2,2,2,2};
static const char *GK5[] = {"QueryInterface","AddRef","Release","GetCapabilities","CheckCapabilities","IsFormatSupported","QueryPreferredFormat","GetTimeFormat","IsUsingTimeFormat","SetTimeFormat","GetDuration","GetStopPosition","GetCurrentPosition","ConvertTimeFormat","SetPositions","GetPositions","GetAvailable","SetRate","GetRate","GetPreroll"};
static const int   GA5[] = {3,1,1,2,2,2,2,2,2,2,2,2,2,6,5,3,3,3,2,2};
static const char **GKN[] = {GK0,GK1,GK2,GK3,GK4,GK5};
static const int   *GKA[] = {GA0,GA1,GA2,GA3,GA4,GA5};
static const int    GKC[] = {18,16,18,16,11,20};
static uint32_t gk_obj[6]; static int gk_ready = 0;
static void gk_build(CPU *c) {
    if (gk_ready) return; gk_ready = 1;
    for (int k = 0; k < 6; k++) {
        IFN[IF_GK + k] = GK_NAME[k];
        vt[IF_GK + k] = build_vtable(c, IF_GK + k, GKC[k], GKN[k], GKA[k], GKC[k] + 4);
    }
}
static void wide_to_ascii(CPU *c, uint32_t p, char *o, int n) { int i = 0; for (; i < n - 1; i++) { uint16_t ch = m_rd16(c, p + 2 * i); if (!ch) break; o[i] = ch < 128 ? ch : '?'; } o[i] = 0; }
static int gk_kind_from_iid(CPU *c, uint32_t iid) {
    uint32_t d = m_rd32(c, iid);
    switch (d) { case 0x56a868a9: return 0; case 0x56a868b1: return 1; case 0x56a868b2: return 2; case 0x56a868b6: case 0x56a868c0: return 3; case 0x56a868b3: return 4; case 0x36b73880: return 5; }
    return -1;
}
/* ---- FilterGraph instances ----
 * Every CoCreateInstance(CLSID_FilterGraph) is its own graph with its own state. The engine creates a new graph per
 * track and releases/stops the old one afterwards; with one shared state, the old graph's Stop() killed the new track.
 * The host has a single music player, owned by the graph that called Run() last; Stop() from any other graph is ignored. */
typedef struct { int used; uint32_t obj[6]; char path[1100]; int64_t dur, base; uint32_t start; int playing, complete_sent; int vol; uint32_t born; } Graph;
static Graph graphs[16]; int tmu_game_vol_db100 = 0;   /* last IBasicAudio::put_Volume (HUD) */
static Graph *gk_graph(CPU *c, uint32_t th) { uint32_t g = m_rd32(c, th + 16); return &graphs[g < 16 ? g : 0]; }
static int64_t music_pos_g(Graph *g) { int64_t p = g->base + (g->playing ? (int64_t)(now_ms() - g->start) * 10000 : 0); return p > g->dur ? g->dur : p; }
static void music_load(Graph *g, const char *winpath) {
    char path[1100]; g->dur = 1000000000LL; g->playing = 0; g->base = 0; g->complete_sent = 0; g->path[0] = 0;
    if (resolve_path(winpath, path, sizeof path) != 1) { fprintf(stderr, "  [music] not found: %s\n", winpath); return; }
    snprintf(g->path, sizeof g->path, "%s", path);
    FILE *f = fopen(path, "rb"); if (!f) return; uint8_t h[4096]; size_t n = fread(h, 1, sizeof h, f); fclose(f);
    if (n < 44 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) return;
    uint32_t avg = 0, dsz = 0; size_t p = 12;
    while (p + 8 <= n) { uint32_t sz; memcpy(&sz, h + p + 4, 4); if (!memcmp(h + p, "fmt ", 4) && p + 20 <= n) memcpy(&avg, h + p + 16, 4); if (!memcmp(h + p, "data", 4)) { dsz = sz; break; } p += 8 + sz + (sz & 1); }
    if (avg && dsz) g->dur = (int64_t)((double)dsz / avg * 1e7);
    fprintf(stderr, "  [music] %s %.1fs\n", path, g->dur / 1e7);
}
static void wr64(CPU *c, uint32_t a, int64_t v) { m_wr32(c, a, (uint32_t)v); m_wr32(c, a + 4, (uint32_t)((uint64_t)v >> 32)); }
static uint32_t gk_obj_new(CPU *c, int k, int g) { uint32_t p = hp_alloc(c, 24); m_wr32(c, p, vt[IF_GK + k]); m_wr32(c, p + 4, 1); m_wr32(c, p + 8, k); m_wr32(c, p + 12, IF_GK + k); m_wr32(c, p + 16, (uint32_t)g); return p; }
static uint32_t com_gk(CPU *c, int kind, int idx) {
    const char *nm = GKN[kind][idx];
    uint32_t th = ARG(0), caller = m_rd32(c, c->r[ESP]);
    Graph *g = gk_graph(c, th); int gi = (int)(g - graphs);
    char buf[260];
    if (idx == 0) {
        int k = gk_kind_from_iid(c, ARG(1));
        if (k < 0) { uint32_t d = m_rd32(c, ARG(1)); if (d == 0) { m_wr32(c, ARG(2), th); return 0; } fprintf(stderr, "  [Graph QI] unknown iid %08x -> E_NOINTERFACE\n", d); m_wr32(c, ARG(2), 0); return 0x80004002u; }
        if (!g->obj[k]) g->obj[k] = gk_obj_new(c, k, gi);
        m_wr32(c, ARG(2), g->obj[k]); return 0;
    }
    if (idx == 2) return 0;   /* Release is handled in com_call; graphs stay valid so a late call from the engine cannot crash */
    if (!strcmp(nm, "RenderFile") && kind <= 1) { wide_to_ascii(c, ARG(1), buf, sizeof buf); fprintf(stderr, "  [Graph#%d RenderFile] %s  (from %08x)\n", gi, buf, caller); music_load(g, buf); return 0; }
    if (kind == 1 && !strcmp(nm, "Run")) {
        fprintf(stderr, "  [Graph#%d Run] playing=%d pos=%.2fs  (from %08x)\n", gi, g->playing, g->base / 1e7, caller);
        if (!g->playing) { g->playing = 1; g->start = now_ms(); if (g->path[0]) { host_music_volume(gi, g->vol); host_music_play(gi, g->path, g->dur, g->base); } }
        return 0; }
    if (kind == 1 && (!strcmp(nm, "Stop") || !strcmp(nm, "Pause") || !strcmp(nm, "StopWhenReady"))) {
        fprintf(stderr, "  [Graph#%d %s] playing=%d  (from %08x, t=%.2fs)\n", gi, nm, g->playing, caller, music_pos_g(g) / 1e7);
        if (g->playing) { g->base = music_pos_g(g); g->playing = 0; host_music_stop(gi); }
        return 0; }
    if (kind == 1 && !strcmp(nm, "GetState")) { if (ARG(2)) m_wr32(c, ARG(2), g->playing ? 2 : 0); return 0; }   /* State_Running / State_Stopped */
    if (kind == 4 && !strcmp(nm, "put_Volume")) { g->vol = (int)ARG(1); tmu_game_vol_db100 = g->vol; host_music_volume(gi, g->vol); { static int n[16]; if (n[gi]++ < 6) fprintf(stderr, "  [Graph#%d put_Volume] %d  (from %08x)\n", gi, g->vol, caller); } return 0; }
    if (kind == 4 && !strcmp(nm, "get_Volume")) { if (ARG(1)) m_wr32(c, ARG(1), (uint32_t)g->vol); return 0; }
    if (kind == 5 && (!strcmp(nm, "GetStopPosition") || !strcmp(nm, "GetDuration"))) { wr64(c, ARG(1), g->dur); return 0; }
    if (kind == 5 && !strcmp(nm, "GetCurrentPosition")) { wr64(c, ARG(1), music_pos_g(g)); return 0; }
    if (kind == 5 && !strcmp(nm, "GetPositions")) { if (ARG(1)) wr64(c, ARG(1), music_pos_g(g)); if (ARG(2)) wr64(c, ARG(2), g->dur); return 0; }
    if (kind == 5 && !strcmp(nm, "SetPositions")) { if (ARG(1) && (ARG(2) & 7) == 1) { g->base = (int64_t)m_rd32(c, ARG(1)) | ((int64_t)m_rd32(c, ARG(1) + 4) << 32); g->start = now_ms(); g->complete_sent = 0; } return 0; }
    if (kind == 2 && !strcmp(nm, "get_Duration")) { double s = g->dur / 1e7; memcpy(c->mem + ARG(1), &s, 8); return 0; }
    if (kind == 2 && !strcmp(nm, "get_CurrentPosition")) { double s = music_pos_g(g) / 1e7; memcpy(c->mem + ARG(1), &s, 8); return 0; }
    if (kind == 2 && !strcmp(nm, "put_CurrentPosition")) { double s; memcpy(&s, c->mem + c->r[ESP] + 8, 8); g->base = (int64_t)(s * 1e7); g->start = now_ms(); g->complete_sent = 0; return 0; }
    if (kind == 3 && !strcmp(nm, "GetEvent")) { if (g->playing && music_pos_g(g) >= g->dur && !g->complete_sent) { g->complete_sent = 1; m_wr32(c, ARG(1), 1); m_wr32(c, ARG(2), 0); m_wr32(c, ARG(3), 0); return 0; } return 0x80004004u; }
    if (kind == 3 && !strcmp(nm, "WaitForCompletion")) { if (music_pos_g(g) >= g->dur) { if (ARG(2)) m_wr32(c, ARG(2), 1); return 0; } return 0x80004004u; }
    { static int gcnt[8][32]; if (idx < 32 && gcnt[kind][idx]++ < 8) fprintf(stderr, "  [Graph#%d] %s::%s(%08x,%08x,%08x)  (from %08x)\n", gi, GK_NAME[kind], nm, ARG(1), ARG(2), ARG(3), caller); }
    return 0;
}

void gk_build_ext(CPU *c) { gk_build(c); }
static uint32_t h_CoCreateInstance_ds(CPU *c) {
    if (m_rd32(c, ARG(0)) == 0x49c47ce5u) {
        dshow_build(c); if (!mms_obj) mms_obj = obj_new(c, IF_MMS, 0);
        fprintf(stderr, "  [CoCreateInstance] AMMultiMediaStream -> %08x\n", mms_obj); m_wr32(c, ARG(4), mms_obj); return 0;
    }
    if (m_rd32(c, ARG(0)) == 0xe436ebb3u) {
        gk_build(c);
        int gi = -1; for (int i = 0; i < 16; i++) if (!graphs[i].used) { gi = i; break; }
        if (gi < 0) { gi = 0; for (int i = 1; i < 16; i++) if (graphs[i].born < graphs[gi].born && !graphs[i].playing) gi = i; }   /* recycle the oldest */
        memset(&graphs[gi], 0, sizeof graphs[gi]); graphs[gi].used = 1; graphs[gi].born = now_ms(); graphs[gi].dur = 1000000000LL;
        graphs[gi].obj[0] = gk_obj_new(c, 0, gi);
        fprintf(stderr, "  [CoCreateInstance] FilterGraph -> %08x (graph #%d)\n", graphs[gi].obj[0], gi); m_wr32(c, ARG(4), graphs[gi].obj[0]); return 0;
    }
    fprintf(stderr, "  [CoCreateInstance] clsid=%08x -> REGDB_E_CLASSNOTREG\n", m_rd32(c, ARG(0))); if (ARG(4)) m_wr32(c, ARG(4), 0); return 0x80040154u;
}

