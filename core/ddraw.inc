/* ---- DirectDraw HLE: COM objects live in guest memory, their vtable slots point at stubs ---- */
#define SURF_MAX 8192
typedef struct { int used; uint32_t w, h, pitch, bpp, buf, caps, obj, back, pal, ck_lo, ck_hi, has_ck; int primary; } Surf;
static Surf surfs[SURF_MAX]; static int nsurf = 0;
typedef struct { uint32_t col[256]; } Pal;
static Pal pals[16]; static int npal = 0;
static uint32_t dd_w = 640, dd_h = 480, dd_bpp = 8;
static uint32_t vt[16];
static uint32_t dd_obj, hwnd_main = 0x00400000;
enum { IF_DD = 1, IF_SURF, IF_PAL, IF_CLIP };

static const char *DDN[] = {"QueryInterface","AddRef","Release","Compact","CreateClipper","CreatePalette","CreateSurface","DuplicateSurface","EnumDisplayModes","EnumSurfaces","FlipToGDISurface","GetCaps","GetDisplayMode","GetFourCCCodes","GetGDISurface","GetMonitorFrequency","GetScanLine","GetVerticalBlankStatus","Initialize","RestoreDisplayMode","SetCooperativeLevel","SetDisplayMode","WaitForVerticalBlank","GetAvailableVidMem"};
static const int DDA[] = {3,1,1,1,4,5,4,3,5,5,1,3,2,3,2,2,2,2,2,1,3,4,3,4};
static const char *SFN[] = {"QueryInterface","AddRef","Release","AddAttachedSurface","AddOverlayDirtyRect","Blt","BltBatch","BltFast","DeleteAttachedSurface","EnumAttachedSurfaces","EnumOverlayZOrders","Flip","GetAttachedSurface","GetBltStatus","GetCaps","GetClipper","GetColorKey","GetDC","GetFlipStatus","GetOverlayPosition","GetPalette","GetPixelFormat","GetSurfaceDesc","Initialize","IsLost","Lock","ReleaseDC","Restore","SetClipper","SetColorKey","SetOverlayPosition","SetPalette","Unlock","UpdateOverlay","UpdateOverlayDisplay","UpdateOverlayZOrder"};
static const int SFA[] = {3,1,1,2,2,6,4,5,3,4,4,3,3,2,2,2,3,2,2,3,2,2,2,3,1,5,2,1,2,3,3,2,2,6,2,3};
static const char *PLN[] = {"QueryInterface","AddRef","Release","GetCaps","GetEntries","Initialize","SetEntries"};
static const int PLA[] = {3,1,1,2,5,3,5};
static const char *CLN[] = {"QueryInterface","AddRef","Release","GetClipList","GetHWnd","Initialize","IsClipListChanged","SetClipList","SetHWnd"};
static const int CLA[] = {3,1,1,4,2,3,2,3,3};
static const char *IFN[16] = {"?","IDirectDraw","IDirectDrawSurface","IDirectDrawPalette","IDirectDrawClipper","IAMMultiMediaStream","IDirectDrawMediaStream","IDirectDrawStreamSample"};
#define IFN2 IFN

static uint32_t make_stub(const char *name, int nargs, hfn fn, int cookie) {
    Imp *im = &imps[nimps]; snprintf(im->dll, sizeof im->dll, "COM"); snprintf(im->name, sizeof im->name, "%s", name);
    im->fn = fn; im->nargs = nargs; im->known = 1; im->cookie = cookie; return STUB_BASE + 8 * nimps++;
}
static uint32_t com_call(CPU *c);
static uint32_t build_vtable(CPU *c, int iface, int count, const char **names, const int *nargs, int slots) {
    uint32_t vt_addr = galloc(4 * slots, 16);
    for (int i = 0; i < slots; i++) {
        char nm[64];
        if (i < count) snprintf(nm, sizeof nm, "%s::%s", IFN[iface], names[i]); else snprintf(nm, sizeof nm, "%s::slot%d", IFN[iface], i);
        m_wr32(c, vt_addr + 4 * i, make_stub(nm, i < count ? nargs[i] : 1, com_call, (iface << 8) | i));
    }
    return vt_addr;
}
static uint32_t obj_new(CPU *c, int iface, int host) {
    uint32_t p = hp_alloc(c, 16); m_wr32(c, p, vt[iface]); m_wr32(c, p + 4, 1); m_wr32(c, p + 8, host); m_wr32(c, p + 12, iface); return p;
}
static Surf *S(CPU *c, uint32_t obj) { return &surfs[m_rd32(c, obj + 8)]; }

static uint32_t now_ms(void);
void nat_report_ext(void);
uint32_t tmu_fb[640 * 480]; volatile int tmu_fb_seq = 0;
static int frame_no = 0, dumped = 0;
static uint32_t pix_rgba(CPU *c, Surf *s, uint32_t v) {
    if (s->bpp == 8) { Pal *p = s->pal ? &pals[s->pal - 1] : (npal ? &pals[0] : NULL); uint32_t e = p ? p->col[v & 255] : v * 0x010101; return 0xFF000000u | ((e & 0xFF) << 16) | (e & 0xFF00) | ((e >> 16) & 0xFF); }
    if (s->bpp == 16) { uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31; return 0xFF000000u | ((r * 255 / 31) << 16) | ((g * 255 / 63) << 8) | (b * 255 / 31); }
    return v | 0xFF000000u;
}
void input_tick(int frame);
static void present(CPU *c, Surf *s) {
    frame_no++; input_tick(frame_no);
    { static int pf = -1, pt = -1; if (pf < 0) { pf = getenv("TMU_PROF_FROM") ? atoi(getenv("TMU_PROF_FROM")) : 0; pt = getenv("TMU_PROF_TO") ? atoi(getenv("TMU_PROF_TO")) : 0; }
      if (pf && frame_no == pf) c->prof = 1;
      if (pt && frame_no == pt) { if (c->prof) cpu_prof_dump(); nat_report_ext(); exit(0); } }
    if (s->primary) { int bp = s->bpp / 8; uint32_t ww = s->w < 640 ? s->w : 640, hh = s->h < 480 ? s->h : 480;
        for (uint32_t y = 0; y < hh; y++) { uint32_t a = s->buf + y * s->pitch;
            for (uint32_t x = 0; x < ww; x++, a += bp) { uint32_t v = bp == 1 ? m_rd8(c, a) : bp == 2 ? m_rd16(c, a) : m_rd32(c, a); tmu_fb[y * 640 + x] = pix_rgba(c, s, v); } }
        tmu_fb_seq++; }
    { static int st = -1; static uint64_t li = 0; static uint32_t lt = 0; if (st < 0) st = getenv("TMU_STATS") != NULL;
      if (st && frame_no % 300 == 0) { uint32_t t = now_ms(); fprintf(stderr, "  [stats] frame %d: %.2f Minstr/frame, %.1f Minstr/s (wall %u ms, total %llu Minstr)\n", frame_no, (c->icount - li) / 300.0 / 1e6, (c->icount - li) / 1e3 / (t - lt ? t - lt : 1), t - lt, (unsigned long long)(c->icount / 1000000)); li = c->icount; lt = t; } }
    const char *dir = getenv("TMU_FRAMES"); if (!dir) return;
    static int every = 0; if (!every) every = getenv("TMU_DUMP_EVERY") ? atoi(getenv("TMU_DUMP_EVERY")) : 60;
    if (frame_no % every != 0 || dumped >= 800) return;
    char fn[256]; snprintf(fn, sizeof fn, "%s/f%04d.ppm", dir, frame_no); FILE *f = fopen(fn, "wb"); if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", s->w, s->h); int bp = s->bpp / 8;
    for (uint32_t y = 0; y < s->h; y++) for (uint32_t x = 0; x < s->w; x++) {
        uint32_t a = s->buf + y * s->pitch + x * bp, v = bp == 1 ? m_rd8(c, a) : bp == 2 ? m_rd16(c, a) : m_rd32(c, a);
        uint32_t px = pix_rgba(c, s, v); fputc((px >> 16) & 255, f); fputc((px >> 8) & 255, f); fputc(px & 255, f);
    }
    fclose(f); dumped++;
}
static void fill_pf(CPU *c, uint32_t p, uint32_t bpp) {
    memset(c->mem + p, 0, 32); m_wr32(c, p, 32);
    if (bpp == 8) { m_wr32(c, p + 4, 0x20 | 0x04); m_wr32(c, p + 12, 8); }
    else if (bpp == 16) { m_wr32(c, p + 4, 0x40); m_wr32(c, p + 12, 16); m_wr32(c, p + 16, 0xF800); m_wr32(c, p + 20, 0x07E0); m_wr32(c, p + 24, 0x001F); }
    else { m_wr32(c, p + 4, 0x40); m_wr32(c, p + 12, bpp); m_wr32(c, p + 16, 0xFF0000); m_wr32(c, p + 20, 0xFF00); m_wr32(c, p + 24, 0xFF); }
}
static void fill_desc(CPU *c, uint32_t d, Surf *s, int with_ptr, uint32_t ptr) {
    memset(c->mem + d, 0, 108); m_wr32(c, d, 108);
    m_wr32(c, d + 4, 1 | 2 | 4 | 8 | 0x1000 | (with_ptr ? 0x800 : 0)); m_wr32(c, d + 8, s->h); m_wr32(c, d + 12, s->w); m_wr32(c, d + 16, s->pitch);
    m_wr32(c, d + 36, ptr); fill_pf(c, d + 72, s->bpp); m_wr32(c, d + 104, s->caps);
}
static int new_surf(CPU *c, uint32_t w, uint32_t h, uint32_t bpp, uint32_t caps, int primary) {
    int i = 0; while (i < nsurf && surfs[i].used) i++;
    if (i == nsurf) { if (nsurf >= SURF_MAX) { fprintf(stderr, "too many surfaces (%d)\n", nsurf); return -1; } nsurf++; }
    Surf *s = &surfs[i]; memset(s, 0, sizeof *s);
    s->used = 1; s->w = w; s->h = h; s->bpp = bpp; s->pitch = (w * (bpp / 8) + 3) & ~3u; s->caps = caps; s->primary = primary;
    s->buf = hp_alloc(c, s->pitch * h + 64); s->obj = obj_new(c, IF_SURF, i); return i;
}
static int rd_rect(CPU *c, uint32_t p, Surf *s, int *x0, int *y0, int *x1, int *y1) {
    if (!p) { *x0 = 0; *y0 = 0; *x1 = s->w; *y1 = s->h; return 0; }
    *x0 = (int)m_rd32(c, p); *y0 = (int)m_rd32(c, p + 4); *x1 = (int)m_rd32(c, p + 8); *y1 = (int)m_rd32(c, p + 12); return 1;
}
static uint32_t px_get(CPU *c, Surf *s, int x, int y) {
    uint32_t a = s->buf + y * s->pitch + x * (s->bpp / 8); int bp = s->bpp / 8;
    return bp == 1 ? m_rd8(c, a) : bp == 2 ? m_rd16(c, a) : m_rd32(c, a);
}
static void px_put(CPU *c, Surf *s, int x, int y, uint32_t v) {
    uint32_t a = s->buf + y * s->pitch + x * (s->bpp / 8); int bp = s->bpp / 8;
    if (bp == 1) m_wr8(c, a, v); else if (bp == 2) m_wr16(c, a, v); else m_wr32(c, a, v);
}
static void do_blt(CPU *c, Surf *d, int dx0, int dy0, int dx1, int dy1, Surf *s, int sx0, int sy0, int sx1, int sy1, int key) {
    int dw = dx1 - dx0, dh = dy1 - dy0, sw = sx1 - sx0, sh = sy1 - sy0;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    for (int y = 0; y < dh; y++) {
        int dy = dy0 + y, sy = sy0 + y * sh / dh; if (dy < 0 || dy >= (int)d->h || sy < 0 || sy >= (int)s->h) continue;
        for (int x = 0; x < dw; x++) {
            int dx = dx0 + x, sx = sx0 + x * sw / dw; if (dx < 0 || dx >= (int)d->w || sx < 0 || sx >= (int)s->w) continue;
            uint32_t v = px_get(c, s, sx, sy);
            if (key && s->has_ck && v >= s->ck_lo && v <= s->ck_hi) continue;
            px_put(c, d, dx, dy, v);
        }
    }
}
static int cur_trace_com = 0;
static uint32_t surf_GetDC(CPU *c, uint32_t obj, uint32_t out);
static uint32_t surf_ReleaseDC(CPU *c, uint32_t obj, uint32_t hdc);

static uint32_t com_dshow(CPU *c, int iface, int idx);
static uint32_t com_gk(CPU *c, int kind, int idx);
static uint32_t com_ds(CPU *c, int iface, int idx);
static uint32_t com_call(CPU *c) {
    int iface = cur->cookie >> 8, idx = cur->cookie & 0xFF; uint32_t th = ARG(0);
    if (getenv("TMU_COM")) fprintf(stderr, "  [com] %s(%08x,%08x,%08x,%08x)\n", cur->name, th, ARG(1), ARG(2), ARG(3));
    if (idx == 0 && iface && iface < 8) { fprintf(stderr, "  [QI %s] iid=%08x\n", IFN[iface], m_rd32(c, ARG(1))); m_wr32(c, ARG(2), th); return 0; }
    if (idx == 1) { uint32_t r = m_rd32(c, th + 4) + 1; m_wr32(c, th + 4, r); return r; }
    if (idx == 2) { uint32_t r = m_rd32(c, th + 4); if (r) r--; m_wr32(c, th + 4, r);
        if (r == 0 && iface == IF_SURF) { Surf *s = S(c, th); if (s->used && s->obj == th) { hp_free(c, s->buf); s->used = 0; hp_free(c, th); } }
        else if (r == 0 && iface == IF_PAL) { hp_free(c, th); }
        return r; }
    if (iface >= 14) return com_ds(c, iface, idx);
    if (iface >= 8) return com_gk(c, iface - 8, idx);
    if (iface >= 5) return com_dshow(c, iface, idx);
    if (iface == IF_DD) switch (idx) {
        case 5: { // CreatePalette(flags, entries, pp, outer)
            int i = npal++; if (ARG(2)) for (int k = 0; k < 256; k++) pals[i].col[k] = m_rd32(c, ARG(2) + 4 * k);
            m_wr32(c, ARG(3), obj_new(c, IF_PAL, i)); return 0; }
        case 4: m_wr32(c, ARG(2), obj_new(c, IF_CLIP, 0)); return 0;
        case 6: { // CreateSurface(desc, pp, outer)
            uint32_t d = ARG(1), fl = m_rd32(c, d + 4), caps = (fl & 1) ? m_rd32(c, d + 104) : 0;
            uint32_t w = (fl & 4) ? m_rd32(c, d + 12) : dd_w, h = (fl & 2) ? m_rd32(c, d + 8) : dd_h, bpp = dd_bpp;
            if ((fl & 0x1000) && (m_rd32(c, d + 76) & 0x40 || m_rd32(c, d + 76) & 0x20)) bpp = m_rd32(c, d + 84);
            int prim = (caps & 0x200) != 0;
            if (prim) { w = dd_w; h = dd_h; bpp = dd_bpp; }
            int i = new_surf(c, w, h, bpp, caps, prim);
            if (i < 0) { m_wr32(c, ARG(2), 0); return 0x8007000Eu; /* E_OUTOFMEMORY */ }
            if (prim && (fl & 0x20) && m_rd32(c, d + 20) > 0) { int b = new_surf(c, w, h, bpp, 4 /*BACKBUFFER*/, 0); surfs[i].back = surfs[b].obj; }
            fprintf(stderr, "  [CreateSurface] flags=%x caps=%x %ux%u bpp=%u -> %08x%s\n", fl, caps, w, h, bpp, surfs[i].obj, surfs[i].back ? " (+backbuf)" : "");
            m_wr32(c, ARG(2), surfs[i].obj); return 0; }
        case 11: memset(c->mem + ARG(1), 0, 316); m_wr32(c, ARG(1), 316); m_wr32(c, ARG(1) + 4, 0x1 | 0x40 | 0x80000000u); return 0;
        case 12: { Surf t = {0}; t.w = dd_w; t.h = dd_h; t.bpp = dd_bpp; t.pitch = dd_w * dd_bpp / 8; fill_desc(c, ARG(1), &t, 0, 0); return 0; }
        case 20: return 0;
        case 21: dd_w = ARG(1); dd_h = ARG(2); dd_bpp = ARG(3); fprintf(stderr, "  [SetDisplayMode] %ux%u %ubpp\n", dd_w, dd_h, dd_bpp); return 0;
        case 22: case 19: case 10: return 0;
        case 23: m_wr32(c, ARG(2), 64u << 20); m_wr32(c, ARG(3), 60u << 20); return 0;
    } else if (iface == IF_SURF) { Surf *s = S(c, th); switch (idx) {
        case 5: { // Blt(dstRect, src, srcRect, flags, fx)
            uint32_t fl = ARG(4); int dx0, dy0, dx1, dy1;
            rd_rect(c, ARG(1), s, &dx0, &dy0, &dx1, &dy1);
            if (fl & 0x400) { uint32_t col = m_rd32(c, ARG(5) + 80); for (int y = dy0; y < dy1; y++) for (int x = dx0; x < dx1; x++) if (x >= 0 && y >= 0 && x < (int)s->w && y < (int)s->h) px_put(c, s, x, y, col); }
            else if (ARG(2)) { Surf *src = S(c, ARG(2)); int sx0, sy0, sx1, sy1; rd_rect(c, ARG(3), src, &sx0, &sy0, &sx1, &sy1);
                if (!ARG(1)) { dx1 = dx0 + (sx1 - sx0); dy1 = dy0 + (sy1 - sy0); }
                do_blt(c, s, dx0, dy0, dx1, dy1, src, sx0, sy0, sx1, sy1, (fl & 0x8000) != 0); }
            if (s->primary) present(c, s); return 0; }
        case 7: { // BltFast(x, y, src, srcRect, trans)
            Surf *src = S(c, ARG(3)); int sx0, sy0, sx1, sy1; rd_rect(c, ARG(4), src, &sx0, &sy0, &sx1, &sy1);
            do_blt(c, s, (int)ARG(1), (int)ARG(2), (int)ARG(1) + sx1 - sx0, (int)ARG(2) + sy1 - sy0, src, sx0, sy0, sx1, sy1, (ARG(5) & 1) != 0);
            if (s->primary) present(c, s); return 0; }
        case 11: { if (s->back) { Surf *b = S(c, s->back); uint32_t t = s->buf; s->buf = b->buf; b->buf = t; } present(c, s); return 0; }
        case 12: if (s->back) { m_wr32(c, ARG(2), s->back); return 0; } return 0x887602ffu;
        case 14: m_wr32(c, ARG(1), s->caps); return 0;
        case 15: return 0x887600ffu;
        case 20: return 0x887600ffu;
        case 21: fill_pf(c, ARG(1), s->bpp); return 0;
        case 22: fill_desc(c, ARG(1), s, 0, 0); return 0;
        case 24: return 0;
        case 25: { // Lock(rect, desc, flags, event)
            int x0, y0, x1, y1; rd_rect(c, ARG(1), s, &x0, &y0, &x1, &y1);
            fill_desc(c, ARG(2), s, 1, s->buf + y0 * s->pitch + x0 * (s->bpp / 8)); return 0; }
        case 17: return surf_GetDC(c, th, ARG(1));
        case 26: return surf_ReleaseDC(c, th, ARG(1));
        case 32: return 0;
        case 27: return 0;
        case 28: return 0;
        case 29: { /* SetColorKey(this, dwFlags, lpDDColorKey): ARG(0)=this, ARG(1)=flags, ARG(2)=key (was read one slot too far, so most keys were never set) */
            uint32_t k = ARG(2);
            if ((ARG(1) & 8 /* DDCKEY_SRCBLT */) && k) { s->ck_lo = m_rd32(c, k); s->ck_hi = m_rd32(c, k + 4); s->has_ck = 1;
                static int nck = 0; if (nck++ < 40) fprintf(stderr, "  [SetColorKey] surf=%08x %ux%u bpp=%u key=%04x..%04x\n", th, s->w, s->h, s->bpp, s->ck_lo, s->ck_hi); }
            return 0; }
        case 31: s->pal = ARG(1) ? m_rd32(c, ARG(1) + 8) + 1 : 0; return 0;
    } } else if (iface == IF_PAL) { Pal *p = &pals[m_rd32(c, th + 8)]; switch (idx) {
        case 4: for (uint32_t k = 0; k < ARG(3); k++) m_wr32(c, ARG(4) + 4 * k, p->col[(ARG(2) + k) & 255]); return 0;
        case 6: for (uint32_t k = 0; k < ARG(3); k++) p->col[(ARG(2) + k) & 255] = m_rd32(c, ARG(4) + 4 * k); return 0;
    } } else if (iface == IF_CLIP) { switch (idx) { case 8: case 5: case 7: return 0; } }
    { static int nlog = 0; if (nlog++ < 30) fprintf(stderr, "[COM unimplemented] %s  this=%08x args %08x %08x %08x %08x (instrs=%llu)\n", cur->name, th, ARG(1), ARG(2), ARG(3), ARG(4), (unsigned long long)c->icount); }
    if (!trace_mode) c->halted = 3; return 0;
}
static uint32_t h_DirectDrawCreate(CPU *c) {
    vt[IF_DD] = build_vtable(c, IF_DD, 24, DDN, DDA, 40); vt[IF_SURF] = build_vtable(c, IF_SURF, 36, SFN, SFA, 48);
    vt[IF_PAL] = build_vtable(c, IF_PAL, 7, PLN, PLA, 8); vt[IF_CLIP] = build_vtable(c, IF_CLIP, 9, CLN, CLA, 12);
    dd_obj = obj_new(c, IF_DD, 0); m_wr32(c, ARG(1), dd_obj); fprintf(stderr, "  [DirectDrawCreate] -> %08x\n", dd_obj); return 0;
}
