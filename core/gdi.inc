/* ---- GDI HLE: DIB sections, memory DCs, DirectDraw surface DCs, (Stretch)Blt between them ----
 * The engine builds a 16bpp DIB with CreateDIBSection, fills it, selects it into a memory DC and
 * StretchBlt()s it onto a DirectDraw surface DC. Everything is plain guest memory, so this is a pixel copy. */
typedef struct { int used; uint32_t bits; int w, h, bpp, pitch, topdown; uint32_t rmask, gmask, bmask; uint32_t pal[256]; int npal; } Dib;
typedef struct { int used; int kind; /* 1 = memory DC, 2 = surface DC */ int dib; int surf; uint32_t surf_obj; } Dc;
static Dib dibs[256];
static Dc dcs[64];
#define HBM_BASE 0x8000u
#define HDC_BASE 0x9000u
#define HBM_STOCK 0x7F01u

static Dib *dib_of(uint32_t h) { return (h >= HBM_BASE && h < HBM_BASE + 256 && dibs[h - HBM_BASE].used) ? &dibs[h - HBM_BASE] : NULL; }
static Dc *dc_of(uint32_t h) { return (h >= HDC_BASE && h < HDC_BASE + 64 && dcs[h - HDC_BASE].used) ? &dcs[h - HDC_BASE] : NULL; }
static uint32_t dc_new(int kind, int dib, int surf, uint32_t surf_obj) {
    for (int i = 0; i < 64; i++) if (!dcs[i].used) { dcs[i].used = 1; dcs[i].kind = kind; dcs[i].dib = dib; dcs[i].surf = surf; dcs[i].surf_obj = surf_obj; return HDC_BASE + i; }
    return 0;
}

/* HBITMAP CreateDIBSection(HDC, const BITMAPINFO *, UINT usage, void **ppvBits, HANDLE hSection, DWORD offset) */
static uint32_t gdi_CreateDIBSection(CPU *c) {
    uint32_t bmi = ARG(1), ppv = ARG(3);
    if (!bmi) return 0;
    int32_t w = (int32_t)m_rd32(c, bmi + 4), h = (int32_t)m_rd32(c, bmi + 8);
    uint32_t bpp = m_rd16(c, bmi + 14), comp = m_rd32(c, bmi + 16), clr = m_rd32(c, bmi + 32), hdr = m_rd32(c, bmi);
    if (w <= 0 || h == 0 || (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32)) { fprintf(stderr, "  [CreateDIBSection] unsupported %dx%d bpp=%u\n", w, h, bpp); return 0; }
    int i = 0; while (i < 256 && dibs[i].used) i++;
    if (i == 256) return 0;
    Dib *d = &dibs[i]; memset(d, 0, sizeof *d);
    d->used = 1; d->w = w; d->topdown = h < 0; d->h = h < 0 ? -h : h; d->bpp = (int)bpp;
    d->pitch = (int)((((uint32_t)w * bpp + 31) / 32) * 4);
    d->rmask = 0x7C00; d->gmask = 0x03E0; d->bmask = 0x001F;                    /* BI_RGB 16bpp = 5-5-5 */
    uint32_t cur = bmi + hdr;
    if (bpp == 16 || bpp == 32) {
        if (comp == 3 /* BI_BITFIELDS */) { d->rmask = m_rd32(c, cur); d->gmask = m_rd32(c, cur + 4); d->bmask = m_rd32(c, cur + 8); }
        else if (bpp == 32) { d->rmask = 0xFF0000; d->gmask = 0xFF00; d->bmask = 0xFF; }
    }
    if (bpp <= 8) {
        int n = clr ? (int)clr : (1 << bpp); if (n > 256) n = 256; d->npal = n;
        if (ARG(2) == 0) for (int k = 0; k < n; k++) d->pal[k] = m_rd32(c, cur + 4 * k) & 0xFFFFFF;   /* RGBQUAD: B,G,R,0 */
    }
    d->bits = hp_alloc(c, (uint32_t)d->pitch * d->h + 64);
    if (ppv) m_wr32(c, ppv, d->bits);
    fprintf(stderr, "  [CreateDIBSection] %dx%d bpp=%u comp=%u %s masks=%x/%x/%x pitch=%d -> bits=%08x hbm=%x\n", w, d->h, bpp, comp, d->topdown ? "top-down" : "bottom-up", d->rmask, d->gmask, d->bmask, d->pitch, d->bits, HBM_BASE + i);
    return HBM_BASE + i;
}
/* int GetObjectA(HGDIOBJ, int cb, void *out): BITMAP (24 bytes) or DIBSECTION (84 bytes) for our DIBs */
static uint32_t gdi_GetObjectA(CPU *c) {
    Dib *d = dib_of(ARG(0)); uint32_t cb = ARG(1), out = ARG(2);
    if (!d || !out || cb < 24) return 0;
    uint32_t n = cb >= 84 ? 84 : 24; memset(c->mem + out, 0, n);
    m_wr32(c, out + 4, d->w); m_wr32(c, out + 8, d->h); m_wr32(c, out + 12, d->pitch); m_wr16(c, out + 16, 1); m_wr16(c, out + 18, d->bpp); m_wr32(c, out + 20, d->bits);
    if (n == 84) {
        uint32_t b = out + 24; m_wr32(c, b, 40); m_wr32(c, b + 4, d->w); m_wr32(c, b + 8, d->topdown ? -d->h : d->h); m_wr16(c, b + 12, 1); m_wr16(c, b + 14, d->bpp);
        m_wr32(c, b + 20, d->pitch * d->h); m_wr32(c, b + 40, d->rmask); m_wr32(c, b + 44, d->gmask); m_wr32(c, b + 48, d->bmask);
    }
    return n;
}
static uint32_t gdi_CreateCompatibleDC(CPU *c) { (void)c; return dc_new(1, -1, -1, 0); }
static uint32_t gdi_DeleteDC(CPU *c) { Dc *d = dc_of(ARG(0)); if (d) d->used = 0; return 1; }
static uint32_t gdi_SelectObject(CPU *c) {
    Dc *dc = dc_of(ARG(0)); uint32_t h = ARG(1); Dib *b = dib_of(h);
    if (dc && b) { uint32_t old = dc->dib >= 0 ? HBM_BASE + dc->dib : HBM_STOCK; dc->dib = (int)(h - HBM_BASE); return old; }
    return 0x7002;     /* pens/brushes/fonts: pretend the previous object was a stock object */
}
static uint32_t gdi_DeleteObject(CPU *c) {
    Dib *d = dib_of(ARG(0));
    if (d) { for (int i = 0; i < 64; i++) if (dcs[i].used && dcs[i].dib == (int)(ARG(0) - HBM_BASE)) dcs[i].dib = -1; hp_free(c, d->bits); d->used = 0; }
    return 1;
}

/* a drawable = DIB or DirectDraw surface, addressed in top-left device coordinates */
typedef struct { uint32_t base; int w, h, pitch, bpp; int flip; uint32_t rm, gm, bm; const uint32_t *pal; Surf *surf; } Drw;
static int drw_of(CPU *c, uint32_t hdc, Drw *o) {
    Dc *dc = dc_of(hdc); if (!dc) return 0; memset(o, 0, sizeof *o);
    if (dc->kind == 1) { if (dc->dib < 0) return 0; Dib *d = &dibs[dc->dib]; o->base = d->bits; o->w = d->w; o->h = d->h; o->pitch = d->pitch; o->bpp = d->bpp; o->flip = !d->topdown; o->rm = d->rmask; o->gm = d->gmask; o->bm = d->bmask; o->pal = d->pal; return 1; }
    Surf *s = &surfs[dc->surf]; if (!s->used) return 0;
    o->base = s->buf; o->w = s->w; o->h = s->h; o->pitch = s->pitch; o->bpp = s->bpp; o->rm = 0xF800; o->gm = 0x07E0; o->bm = 0x001F; o->surf = s; return 1;
}
static uint32_t ch_scale(uint32_t v, uint32_t m) { if (!m) return 0; int sh = __builtin_ctz(m); uint32_t mx = m >> sh; return ((v & m) >> sh) * 255 / mx; }
static uint32_t drw_get(CPU *c, Drw *d, int x, int y) {     /* -> 0xRRGGBB (8bpp: palette index in the low byte when there is no palette) */
    uint32_t a = d->base + (uint32_t)(d->flip ? d->h - 1 - y : y) * d->pitch;
    switch (d->bpp) {
    case 1: { uint32_t v = (m_rd8(c, a + x / 8) >> (7 - x % 8)) & 1; return d->pal ? d->pal[v] : v * 0xFFFFFF; }
    case 4: { uint32_t v = m_rd8(c, a + x / 2); v = (x & 1) ? v & 15 : v >> 4; return d->pal ? d->pal[v] : v * 0x111111; }
    case 8: { uint32_t v = m_rd8(c, a + x); if (d->pal) return d->pal[v]; if (d->surf) { Pal *p = d->surf->pal ? &pals[d->surf->pal - 1] : (npal ? &pals[0] : NULL); uint32_t e = p ? p->col[v] : v * 0x010101; return ((e & 0xFF) << 16) | (e & 0xFF00) | ((e >> 16) & 0xFF); } return v * 0x010101; }
    case 16: { uint32_t v = m_rd16(c, a + 2 * x); return (ch_scale(v, d->rm) << 16) | (ch_scale(v, d->gm) << 8) | ch_scale(v, d->bm); }
    case 24: return m_rd8(c, a + 3 * x + 2) << 16 | m_rd8(c, a + 3 * x + 1) << 8 | m_rd8(c, a + 3 * x);
    default: return m_rd32(c, a + 4 * x) & 0xFFFFFF;
    }
}
static void drw_put(CPU *c, Drw *d, int x, int y, uint32_t rgb) {
    uint32_t a = d->base + (uint32_t)(d->flip ? d->h - 1 - y : y) * d->pitch; uint32_t r = rgb >> 16 & 255, g = rgb >> 8 & 255, b = rgb & 255;
    switch (d->bpp) {
    case 16: { uint32_t rs = __builtin_ctz(d->rm), gs = __builtin_ctz(d->gm), bs = __builtin_ctz(d->bm);
        uint32_t rb = (uint32_t)__builtin_popcount(d->rm), gb = (uint32_t)__builtin_popcount(d->gm), bb = (uint32_t)__builtin_popcount(d->bm);
        m_wr16(c, a + 2 * x, (uint16_t)(((r >> (8 - rb)) << rs) | ((g >> (8 - gb)) << gs) | ((b >> (8 - bb)) << bs))); break; }
    case 24: m_wr8(c, a + 3 * x, b); m_wr8(c, a + 3 * x + 1, g); m_wr8(c, a + 3 * x + 2, r); break;
    case 32: m_wr32(c, a + 4 * x, rgb); break;
    default: break;      /* writing into palettized targets is not needed by the engine */
    }
}
static int gdi_blit(CPU *c, uint32_t hd, int dx, int dy, int dw, int dh, uint32_t hs, int sx, int sy, int sw, int sh) {
    Drw d, s; if (!drw_of(c, hd, &d) || !drw_of(c, hs, &s)) return 0;
    int fx = 0, fy = 0;
    if (dw < 0) { dx += dw; dw = -dw; fx ^= 1; } if (dh < 0) { dy += dh; dh = -dh; fy ^= 1; }
    if (sw < 0) { sx += sw; sw = -sw; fx ^= 1; } if (sh < 0) { sy += sh; sh = -sh; fy ^= 1; }
    if (dw == 0 || dh == 0 || sw == 0 || sh == 0) return 1;
    for (int y = 0; y < dh; y++) {
        int ty = dy + y; if (ty < 0 || ty >= d.h) continue;
        int py = (int)((int64_t)y * sh / dh); if (fy) py = sh - 1 - py; py += sy; if (py < 0 || py >= s.h) continue;
        for (int x = 0; x < dw; x++) {
            int tx = dx + x; if (tx < 0 || tx >= d.w) continue;
            int px = (int)((int64_t)x * sw / dw); if (fx) px = sw - 1 - px; px += sx; if (px < 0 || px >= s.w) continue;
            drw_put(c, &d, tx, ty, drw_get(c, &s, px, py));
        }
    }
    return 1;
}
static uint32_t gdi_StretchBlt(CPU *c) {
    static int n = 0; if (n++ < 12) fprintf(stderr, "  [StretchBlt] dst=%x (%d,%d %dx%d) src=%x (%d,%d %dx%d) rop=%08x\n", ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), ARG(5), (int)ARG(6), (int)ARG(7), (int)ARG(8), (int)ARG(9), ARG(10));
    return gdi_blit(c, ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), ARG(5), (int)ARG(6), (int)ARG(7), (int)ARG(8), (int)ARG(9));
}
static uint32_t gdi_BitBlt(CPU *c) {
    static int n = 0; if (n++ < 12) fprintf(stderr, "  [BitBlt] dst=%x (%d,%d %dx%d) src=%x (%d,%d) rop=%08x\n", ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), ARG(5), (int)ARG(6), (int)ARG(7), ARG(8));
    return gdi_blit(c, ARG(0), (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), ARG(5), (int)ARG(6), (int)ARG(7), (int)ARG(3), (int)ARG(4));
}
/* IDirectDrawSurface::GetDC / ReleaseDC */
static uint32_t surf_GetDC(CPU *c, uint32_t obj, uint32_t out) {
    uint32_t h = dc_new(2, -1, (int)m_rd32(c, obj + 8), obj); if (!h) return 0x8876FFFFu; m_wr32(c, out, h); return 0;
}
static uint32_t surf_ReleaseDC(CPU *c, uint32_t obj, uint32_t hdc) {
    Dc *d = dc_of(hdc); if (d) { Surf *s = &surfs[d->surf]; d->used = 0; if (s->used && s->primary) present(c, s); } (void)obj; return 0;
}
