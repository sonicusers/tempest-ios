/* ---- audio HLE: winmm mmio (RIFF file reader), waveOut, sndPlaySound ---- */
#define MAXMM 32
static struct { FILE *f; long pos; uint32_t buf, bufoff, buflen; int used; } mm[MAXMM];
#define MMBUF 8192
static FILE *wave_dump = NULL; static uint32_t wave_total = 0;

static void wave_note(CPU *c, uint32_t data, uint32_t len, const char *who) {
    static int n = 0; if (n++ < 6) fprintf(stderr, "  [audio] %s: %u bytes\n", who, len);
    const char *d = getenv("TMU_AUDIO_DUMP"); if (!d) return;
    if (!wave_dump) { wave_dump = fopen(d, "wb"); if (!wave_dump) return; uint8_t z[44] = {0}; fwrite(z, 1, 44, wave_dump); }
    fwrite(c->mem + data, 1, len, wave_dump); wave_total += len;
}
static void wave_dump_close(void) {
    if (!wave_dump) return; uint8_t h[44]; uint32_t sr = 22050, br = 22050 * 4, rs = 36 + wave_total, fs = 16; uint16_t fmt = 1, ch = 2, ba = 4, bps = 16;
    memcpy(h, "RIFF", 4); memcpy(h + 4, &rs, 4); memcpy(h + 8, "WAVEfmt ", 8); memcpy(h + 16, &fs, 4); memcpy(h + 20, &fmt, 2); memcpy(h + 22, &ch, 2);
    memcpy(h + 24, &sr, 4); memcpy(h + 28, &br, 4); memcpy(h + 32, &ba, 2); memcpy(h + 34, &bps, 2); memcpy(h + 36, "data", 4); memcpy(h + 40, &wave_total, 4);
    fseek(wave_dump, 0, SEEK_SET); fwrite(h, 1, 44, wave_dump); fclose(wave_dump); wave_dump = NULL;
}
static int mmget(uint32_t h) { return (h >= 0x4000 && h < 0x4000 + MAXMM && mm[h - 0x4000].used) ? (int)(h - 0x4000) : -1; }
static uint32_t w_mmioOpenA(CPU *c) {
    char path[1100]; if (!ARG(0)) return 0;
    if (resolve_path(STR(ARG(0)), path, sizeof path) != 1) { static int nl = 0; if (nl++ < 60) fprintf(stderr, "  [mmioOpen] NOT FOUND %s\n", STR(ARG(0))); return 0; }
    { static int nl = 0; if (nl++ < 60) fprintf(stderr, "  [mmioOpen] %s\n", STR(ARG(0))); }
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    for (int i = 0; i < MAXMM; i++) if (!mm[i].used) { mm[i].used = 1; mm[i].f = f; mm[i].pos = 0; mm[i].buf = hp_alloc(c, MMBUF); mm[i].bufoff = 0; mm[i].buflen = 0; if (ARG(1)) m_wr32(c, ARG(1) + 12, 0); return 0x4000 + i; }
    fclose(f); return 0;
}
static uint32_t w_mmioClose(CPU *c) { int i = mmget(ARG(0)); if (i < 0) return 0; fclose(mm[i].f); hp_free(c, mm[i].buf); mm[i].used = 0; return 0; }
static void mm_fill(CPU *c, int i) { fseek(mm[i].f, mm[i].pos, SEEK_SET); size_t n = fread(c->mem + mm[i].buf, 1, MMBUF, mm[i].f); mm[i].bufoff = mm[i].pos; mm[i].buflen = (uint32_t)n; }
static void mm_report(CPU *c, int i, uint32_t info) {
    m_wr32(c, info + 20, MMBUF); m_wr32(c, info + 24, mm[i].buf); m_wr32(c, info + 28, mm[i].buf); m_wr32(c, info + 32, mm[i].buf + mm[i].buflen);
    m_wr32(c, info + 36, mm[i].buf + MMBUF); m_wr32(c, info + 40, mm[i].bufoff); m_wr32(c, info + 44, mm[i].bufoff + mm[i].buflen); m_wr32(c, info + 68, 0x4000 + i);
}
static uint32_t w_mmioGetInfo(CPU *c) { int i = mmget(ARG(0)); if (i < 0) return 0xB; mm_fill(c, i); mm_report(c, i, ARG(1)); return 0; }
static uint32_t w_mmioSetInfo(CPU *c) { int i = mmget(ARG(0)); if (i < 0) return 0xB; uint32_t nx = m_rd32(c, ARG(1) + 28), bf = m_rd32(c, ARG(1) + 24); mm[i].pos = mm[i].bufoff + (long)(nx - bf); return 0; }
static uint32_t w_mmioAdvance(CPU *c) { int i = mmget(ARG(0)); if (i < 0) return 0xB; uint32_t info = ARG(1);
    if (info) { uint32_t nx = m_rd32(c, info + 28), bf = m_rd32(c, info + 24); mm[i].pos = mm[i].bufoff + (long)(nx - bf); mm_fill(c, i); mm_report(c, i, info); } return 0; }
static uint32_t w_mmioSeek(CPU *c) { int i = mmget(ARG(0)); if (i < 0) return 0xFFFFFFFFu; int32_t off = (int32_t)ARG(1); int org = (int)ARG(2);
    if (org == 0) mm[i].pos = off; else if (org == 1) mm[i].pos += off; else { fseek(mm[i].f, 0, SEEK_END); mm[i].pos = ftell(mm[i].f) + off; } return (uint32_t)mm[i].pos; }
static uint32_t w_mmioRead(CPU *c) { int i = mmget(ARG(0)); if (i < 0) return 0xFFFFFFFFu; fseek(mm[i].f, mm[i].pos, SEEK_SET); size_t n = fread(c->mem + ARG(1), 1, ARG(2), mm[i].f); mm[i].pos += (long)n; return (uint32_t)n; }
static int mm_hdr(CPU *c, int i, uint32_t ck) {   /* read chunk header at pos into MMCKINFO */
    uint8_t h[12]; fseek(mm[i].f, mm[i].pos, SEEK_SET); if (fread(h, 1, 8, mm[i].f) != 8) return 0;
    uint32_t id, sz; memcpy(&id, h, 4); memcpy(&sz, h + 4, 4); m_wr32(c, ck, id); m_wr32(c, ck + 4, sz); m_wr32(c, ck + 8, 0);
    if (id == 0x46464952 || id == 0x5453494C) { if (fread(h + 8, 1, 4, mm[i].f) != 4) return 0; memcpy(&id, h + 8, 4); m_wr32(c, ck + 8, id); m_wr32(c, ck + 12, mm[i].pos + 12); }
    else m_wr32(c, ck + 12, mm[i].pos + 8);
    return 1;
}
static uint32_t w_mmioDescend(CPU *c) {
    int i = mmget(ARG(0)); if (i < 0) return 0xB; uint32_t ck = ARG(1), parent = ARG(2), fl = ARG(3);
    long end = 0x7FFFFFFF; if (parent) { end = (long)m_rd32(c, parent + 12) + (long)m_rd32(c, parent + 4); if (!(fl & 0x70)) {} }
    if (!(fl & 0x70)) { if (!mm_hdr(c, i, ck)) return 0x10B; mm[i].pos = (long)m_rd32(c, ck + 12); return 0; }
    uint32_t want = m_rd32(c, ck), wtype = m_rd32(c, ck + 8);
    while (mm[i].pos + 8 <= end) {
        long start = mm[i].pos;
        if (!mm_hdr(c, i, ck)) return 0x10B;
        uint32_t id = m_rd32(c, ck), sz = m_rd32(c, ck + 4), ty = m_rd32(c, ck + 8);
        int ok = (fl & 0x10) ? id == want : (fl & 0x20) ? (id == 0x46464952 && ty == wtype) : (id == 0x5453494C && ty == wtype);
        if (ok) { mm[i].pos = (long)m_rd32(c, ck + 12); return 0; }
        mm[i].pos = start + 8 + sz + (sz & 1);
    }
    return 0x10B; }
static uint32_t w_mmioAscend(CPU *c) { int i = mmget(ARG(0)); if (i < 0) return 0xB; uint32_t ck = ARG(1); mm[i].pos = (long)m_rd32(c, ck + 12) + (long)m_rd32(c, ck + 4); if (m_rd32(c, ck + 8)) mm[i].pos -= 4; mm[i].pos += mm[i].pos & 1; return 0; }

/* waveOut: accept everything, treat buffers as instantly played */
static uint32_t w_waveOutOpen(CPU *c) {
    uint32_t ph = ARG(0), fmt = ARG(2); if (!fmt) fprintf(stderr, "  [waveOutOpen] fmt=NULL flags=%08x\n", ARG(5)); if (fmt) fprintf(stderr, "  [waveOutOpen] tag=%u ch=%u rate=%u bits=%u flags=%08x\n", m_rd16(c, fmt), m_rd16(c, fmt + 2), m_rd32(c, fmt + 4), m_rd16(c, fmt + 14), ARG(5));
    if (ARG(5) & 0x00040000u) return 0;      /* WAVE_FORMAT_QUERY */
    if (ph) m_wr32(c, ph, 0x5000); return 0; }
static uint32_t w_waveOutPrepare(CPU *c) { uint32_t h = ARG(1); m_wr32(c, h + 16, m_rd32(c, h + 16) | 2); return 0; }
static uint32_t w_waveOutUnprepare(CPU *c) { uint32_t h = ARG(1); m_wr32(c, h + 16, m_rd32(c, h + 16) & ~2u); return 0; }
static uint32_t w_waveOutWrite(CPU *c) { uint32_t h = ARG(1); wave_note(c, m_rd32(c, h), m_rd32(c, h + 4), "waveOutWrite"); m_wr32(c, h + 16, (m_rd32(c, h + 16) | 1) & ~0u); return 0; }
static uint32_t w_sndPlaySoundA(CPU *c) { if (ARG(0)) fprintf(stderr, "  [sndPlaySound] %s\n", STR(ARG(0))); return 1; }
