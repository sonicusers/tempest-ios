/* ---- native replacements for hot guest functions ---- */
/* 0x10012f80: RLE (palette indexed) sprite -> RGB565 framebuffer, blended through three 32x32 lookup tables (R, G, B).
 * cdecl(x, y, sprite*, tableR*, tableG*, tableB*).  sprite: +8 width, +0xC height, +0x18 palette (u16[256]), +0x1C RLE stream.
 * Stream: u16 runs; per run: u16 skip (linear dest pixels), u8 b0, u8 b1 (count = b0*4 + b1), then `count` palette indices.
 * Globals: 0x100bc768 clip right, 0x100bc76c clip bottom, 0x100bc770 pitch (pixels), 0x102f6918 framebuffer, 0x103125a0 clip left, 0x103125a4 clip top. */
static int nat_enabled = 1, nat_verify = 0;
static unsigned long nat_calls = 0, nat_bad = 0;
static int nat_sprite(CPU *c) {
    uint32_t E = c->r[ESP];
    int32_t x = (int32_t)m_rd32(c, E + 4), y = (int32_t)m_rd32(c, E + 8);
    uint32_t spr = m_rd32(c, E + 0xC), t0 = m_rd32(c, E + 0x10), t1 = m_rd32(c, E + 0x14), t2 = m_rd32(c, E + 0x18);
    int32_t right = (int32_t)m_rd32(c, 0x100bc768), bottom = (int32_t)m_rd32(c, 0x100bc76c), pitch = (int32_t)m_rd32(c, 0x100bc770);
    int32_t left = (int32_t)m_rd32(c, 0x103125a0), top = (int32_t)m_rd32(c, 0x103125a4); uint32_t fb = m_rd32(c, 0x102f6918);
    c->eip = m_rd32(c, E); c->r[ESP] = E + 4; c->r[EAX] = 0;
    if (x >= right || y >= bottom) return 1;
    int32_t w = (int32_t)m_rd32(c, spr + 8), xend = x + w; if (xend <= left) return 1;
    int32_t h = (int32_t)m_rd32(c, spr + 0xC); if (y + h <= top) return 1;
    uint32_t dst = fb + ((uint32_t)pitch * (uint32_t)y + (uint32_t)x) * 2u;
    uint32_t pal = m_rd32(c, spr + 0x18), rle = m_rd32(c, spr + 0x1C);
    uint32_t runs = m_rd16(c, rle); rle += 2; if (!runs) return 1;
    int32_t cx = x, cy = y; uint32_t memsz = c->memsz; uint8_t *M = c->mem;
    for (;;) {
        uint32_t skip = m_rd16(c, rle); rle += 2; cx += (int32_t)skip; dst += skip * 2u;
        if (cx > xend) { do { cx -= pitch; cy++; if (cy >= bottom) return 1; } while (cx > xend); }
        uint32_t b0 = m_rd8(c, rle), b1 = m_rd8(c, rle + 1); rle += 2; uint32_t cnt = b1 + b0 * 4u;
        for (uint32_t i = 0; i < cnt; i++, dst += 2, rle++, cx++) {
            if (cy < top || cx < left || cx >= right) continue;
            if (dst + 1 >= memsz) continue;
            uint32_t d, col; memcpy(&d, M + dst, 2); d &= 0xFFFF;
            uint32_t pa = pal + (uint32_t)M[rle] * 2u; col = 0; if (pa + 1 < memsz) memcpy(&col, M + pa, 2); col &= 0xFFFF;
            uint32_t gi = (((d >> 6) & 0x1F) << 5) + ((col >> 6) & 0x1F), ri = ((d >> 11) << 5) + (col >> 11), bi = ((d & 0x1F) << 5) + (col & 0x1F);
            uint16_t v = m_rd16(c, t1 + gi * 2) | m_rd16(c, t0 + ri * 2) | m_rd16(c, t2 + bi * 2);
            memcpy(M + dst, &v, 2);
        }
        if (--runs == 0) return 1;
    }
}

/* 0x10037660: copy one 48x32 RGB565 tile (x, y, src) to the 640-pixel-wide screen at [0x100dc9f0], no clipping */
static int nat_tile(CPU *c) {
    uint32_t E = c->r[ESP]; int32_t x = (int32_t)m_rd32(c, E + 4), y = (int32_t)m_rd32(c, E + 8); uint32_t src = m_rd32(c, E + 0xC), fb = m_rd32(c, 0x100dc9f0);
    c->eip = m_rd32(c, E); c->r[ESP] = E + 4; c->r[EAX] = 0;
    uint32_t dst = fb + ((uint32_t)y * 640u + (uint32_t)x) * 2u;
    for (int r = 0; r < 32; r++) { uint32_t d = dst + r * 1280u, s = src + r * 96u; if (d + 96 <= c->memsz && s + 96 <= c->memsz) memmove(c->mem + d, c->mem + s, 96); }
    return 1;
}
/* 0x100376a0: same tile copy clipped to x in [8, 632), y in [0, 480) */
static int nat_tile_clip(CPU *c) {
    uint32_t E = c->r[ESP]; int32_t x = (int32_t)m_rd32(c, E + 4), y = (int32_t)m_rd32(c, E + 8); uint32_t src = m_rd32(c, E + 0xC), fb = m_rd32(c, 0x100dc9f0);
    c->eip = m_rd32(c, E); c->r[ESP] = E + 4; c->r[EAX] = 0;
    uint32_t esi = fb + ((uint32_t)y * 640u + (uint32_t)x) * 2u;
    int32_t left = x < 8 ? 8 - x : 0, top = 0;
    if (y < 0) { top = -y; esi += (uint32_t)top * 1280u; src += (uint32_t)top * 96u; }
    int32_t rows = 0x20, width = 0x30;
    if (y + 0x20 > 0x1df) rows = 0x1e0 - y;
    if (x + 0x30 > 0x277) width = 0x278 - x;
    if (top >= rows) return 1;
    for (int32_t r = rows - top; r > 0; r--, esi += 0x500u, src += 0x60u) {
        if (left >= width) continue;
        uint32_t d = esi + (uint32_t)left * 2u, s = src + (uint32_t)left * 2u, bytes = (uint32_t)(width - left) * 2u;
        if (d + bytes <= c->memsz && s + bytes <= c->memsz) memmove(c->mem + d, c->mem + s, bytes);
    }
    return 1;
}
/* 0x10037770: 48x32 tile copy that skips zero (transparent) pixels, no clipping */
static int nat_tile_key(CPU *c) {
    uint32_t E = c->r[ESP]; int32_t x = (int32_t)m_rd32(c, E + 4), y = (int32_t)m_rd32(c, E + 8); uint32_t src = m_rd32(c, E + 0xC), fb = m_rd32(c, 0x100dc9f0);
    c->eip = m_rd32(c, E); c->r[ESP] = E + 4; c->r[EAX] = 0;
    uint32_t dst = fb + ((uint32_t)y * 640u + (uint32_t)x) * 2u;
    for (int r = 0; r < 32; r++, dst += 1280u, src += 96u) {
        if (dst + 96 > c->memsz || src + 96 > c->memsz) continue;
        for (int p = 0; p < 48; p++) { uint16_t w; memcpy(&w, c->mem + src + p * 2, 2); if (w) memcpy(c->mem + dst + p * 2, &w, 2); }
    }
    return 1;
}

typedef struct { const char *name; int (*fn)(CPU *); uint32_t fb_global, vsize; unsigned long calls, bad, checked; } NatHook;
static NatHook nat_hooks[] = {
    { "sprite blend", nat_sprite, 0x102f6918, 0, 0, 0, 0 },
    { "tile copy", nat_tile, 0x100dc9f0, 0x100000, 0, 0, 0 },
    { "tile copy (clipped)", nat_tile_clip, 0x100dc9f0, 0x100000, 0, 0, 0 },
    { "tile copy (keyed)", nat_tile_key, 0x100dc9f0, 0x100000, 0, 0, 0 },
};
static int nat_hook(CPU *c, int i) {
    NatHook *h = &nat_hooks[i];
    if (!nat_enabled) return 0;
    h->calls++; nat_calls++;
    static int every = 0; if (!every) every = getenv("TMU_VERIFY_EVERY") ? atoi(getenv("TMU_VERIFY_EVERY")) : 1;
    if (!nat_verify || (h->calls % every)) return h->fn(c);
    /* verification: run native, restore, run the original guest code, compare the framebuffer */
    uint32_t fb = m_rd32(c, h->fb_global), size = h->vsize;
    if (!size) { uint32_t pitch = m_rd32(c, 0x100bc770), bottom = m_rd32(c, 0x100bc76c); size = pitch * (bottom + 1) * 2; }
    if (size > 0x400000 || !size) size = 0x400000;
    uint32_t sr[8], seip = c->eip, sfl = c->eflags, E = c->r[ESP], ret = m_rd32(c, E); memcpy(sr, c->r, sizeof sr);
    uint8_t *snap = malloc(size), *nat = malloc(size); memcpy(snap, c->mem + fb, size);
    h->fn(c); memcpy(nat, c->mem + fb, size);
    memcpy(c->mem + fb, snap, size); memcpy(c->r, sr, sizeof sr); c->eip = seip; c->eflags = sfl;
    uint32_t stop = c->stop_eip; c->stop_eip = ret; c->hook_off = 1; c->halted = 0; int sl = c->slice; c->slice = 0;
    cpu_run(c, 400000000ull);
    c->hook_off = 0; c->stop_eip = stop; c->halted = 0; c->slice = sl;
    size_t diff = 0, first = 0; for (size_t k = 0; k < size; k++) if (nat[k] != c->mem[fb + k]) { if (!diff) first = k; diff++; }
    h->checked++;
    if (diff) { h->bad++; nat_bad++; if (h->bad <= 5) fprintf(stderr, "  [verify] MISMATCH %s call #%lu: %zu bytes differ, first at fb+%zu (native %02x, guest %02x)\n", h->name, h->calls, diff, first, nat[first], c->mem[fb + first]); }
    free(snap); free(nat);
    static unsigned long chk = 0; if (++chk % 100 == 0) fprintf(stderr, "  [verify] %lu calls checked, %lu mismatches\n", chk, nat_bad);
    return 1;
}
static int hk0(CPU *c) { return nat_hook(c, 0); }
static int hk1(CPU *c) { return nat_hook(c, 1); }
static int hk2(CPU *c) { return nat_hook(c, 2); }
static int hk3(CPU *c) { return nat_hook(c, 3); }
static int hk_sfxtrace(CPU *c) {   /* diagnostics only: log entry into the game's sound-init functions, never handles the call */
    static int n = 0; if (n++ < 40) fprintf(stderr, "  [sfx-trace] enter %08x ret=%08x args %08x %08x %08x %08x\n", c->eip, m_rd32(c, c->r[ESP]), m_rd32(c, c->r[ESP] + 4), m_rd32(c, c->r[ESP] + 8), m_rd32(c, c->r[ESP] + 12), m_rd32(c, c->r[ESP] + 16));
    return 0;
}
static void nat_init(void) {
    if (getenv("TMU_NONATIVE")) nat_enabled = 0;
    nat_verify = getenv("TMU_VERIFY") != NULL;
    cpu_add_hook(0x10012f80, hk0); cpu_add_hook(0x10037660, hk1); cpu_add_hook(0x100376a0, hk2); cpu_add_hook(0x10037770, hk3);
    cpu_add_hook(0x10031540, hk_sfxtrace); cpu_add_hook(0x10031600, hk_sfxtrace);
}
static void nat_report(void) {
    for (int i = 0; i < 4; i++) if (nat_hooks[i].calls) fprintf(stderr, "  [native] %-20s calls: %lu%s\n", nat_hooks[i].name, nat_hooks[i].calls, nat_verify ? (nat_hooks[i].bad ? "  (MISMATCHES FOUND)" : "  (verified identical)") : "");
}

void nat_report_ext(void) { nat_report(); }
