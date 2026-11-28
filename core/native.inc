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
static int nat_sprite_hook(CPU *c) {
    if (!nat_enabled) return 0;
    nat_calls++;
    static int every = 0; if (!every) every = getenv("TMU_VERIFY_EVERY") ? atoi(getenv("TMU_VERIFY_EVERY")) : 1;
    if (!nat_verify || (nat_calls % every)) return nat_sprite(c);
    /* verification: run native, then restore and run the original guest code, compare the framebuffer */
    uint32_t fb = m_rd32(c, 0x102f6918), pitch = m_rd32(c, 0x100bc770), bottom = m_rd32(c, 0x100bc76c);
    uint32_t size = pitch * (bottom + 1) * 2; if (size > 0x400000 || !size) size = 0x400000;
    uint32_t sr[8], seip = c->eip, sfl = c->eflags, E = c->r[ESP], ret = m_rd32(c, E); memcpy(sr, c->r, sizeof sr);
    uint8_t *snap = malloc(size), *nat = malloc(size); memcpy(snap, c->mem + fb, size);
    nat_sprite(c); memcpy(nat, c->mem + fb, size);
    memcpy(c->mem + fb, snap, size); memcpy(c->r, sr, sizeof sr); c->eip = seip; c->eflags = sfl;
    uint32_t stop = c->stop_eip; c->stop_eip = ret; c->hook_off = 1; c->halted = 0; int sl = c->slice; c->slice = 0;
    cpu_run(c, 400000000ull);
    c->hook_off = 0; c->stop_eip = stop; c->halted = 0; c->slice = sl;
    size_t diff = 0, first = 0; for (size_t i = 0; i < size; i++) if (nat[i] != c->mem[fb + i]) { if (!diff) first = i; diff++; }
    if (diff) { nat_bad++; if (nat_bad <= 5) fprintf(stderr, "  [verify] MISMATCH call #%lu: %zu bytes differ, first at fb+%zu (native %02x, guest %02x)\n", nat_calls, diff, first, nat[first], c->mem[fb + first]); }
    free(snap); free(nat);
    static unsigned long chk = 0; chk++; if (chk % 50 == 0) fprintf(stderr, "  [verify] %lu calls checked (of %lu), %lu mismatches\n", chk, nat_calls, nat_bad);
    return 1;
}
static void nat_init(void) {
    if (getenv("TMU_NONATIVE")) nat_enabled = 0;
    nat_verify = getenv("TMU_VERIFY") != NULL;
    cpu_add_hook(0x10012f80, nat_sprite_hook);
}
static void nat_report(void) { if (nat_calls) fprintf(stderr, "  [native] sprite blend calls: %lu%s\n", nat_calls, nat_verify ? (nat_bad ? " (MISMATCHES FOUND)" : " (all verified identical)") : ""); }
