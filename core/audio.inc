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
    if (id == 0x46464952 || id == 0x5453494C) { if (fread(h + 8, 1, 4, mm[i].f) != 4) return 0; memcpy(&id, h + 8, 4); m_wr32(c, ck + 8, id); m_wr32(c, ck + 12, mm[i].pos + 8); }
    else m_wr32(c, ck + 12, mm[i].pos + 8);
    return 1;
}
static long mm_after_hdr(CPU *c, uint32_t ck) { return (long)m_rd32(c, ck + 12) + (m_rd32(c, ck + 8) ? 4 : 0); }
static uint32_t w_mmioDescend(CPU *c) {
    int i = mmget(ARG(0)); if (i < 0) return 0xB; uint32_t ck = ARG(1), parent = ARG(2), fl = ARG(3);
    long end = 0x7FFFFFFF; if (parent) { end = (long)m_rd32(c, parent + 12) + (long)m_rd32(c, parent + 4); if (!(fl & 0x70)) {} }
    if (!(fl & 0x70)) { if (!mm_hdr(c, i, ck)) return 0x10B; mm[i].pos = mm_after_hdr(c, ck); return 0; }
    uint32_t want = m_rd32(c, ck), wtype = m_rd32(c, ck + 8);
    while (mm[i].pos + 8 <= end) {
        long start = mm[i].pos;
        if (!mm_hdr(c, i, ck)) return 0x10B;
        uint32_t id = m_rd32(c, ck), sz = m_rd32(c, ck + 4), ty = m_rd32(c, ck + 8);
        int ok = (fl & 0x10) ? id == want : (fl & 0x20) ? (id == 0x46464952 && ty == wtype) : (id == 0x5453494C && ty == wtype);
        if (ok) { mm[i].pos = mm_after_hdr(c, ck); return 0; }
        mm[i].pos = start + 8 + sz + (sz & 1);
    }
    return 0x10B; }
static uint32_t w_mmioAscend(CPU *c) { int i = mmget(ARG(0)); if (i < 0) return 0xB; uint32_t ck = ARG(1); mm[i].pos = (long)m_rd32(c, ck + 12) + (long)m_rd32(c, ck + 4); mm[i].pos += mm[i].pos & 1; return 0; }

/* waveOut: accept everything, treat buffers as instantly played */
static uint32_t w_waveOutOpen(CPU *c) {
    uint32_t ph = ARG(0), fmt = ARG(2); if (!fmt) fprintf(stderr, "  [waveOutOpen] fmt=NULL flags=%08x\n", ARG(5)); if (fmt) fprintf(stderr, "  [waveOutOpen] tag=%u ch=%u rate=%u bits=%u flags=%08x\n", m_rd16(c, fmt), m_rd16(c, fmt + 2), m_rd32(c, fmt + 4), m_rd16(c, fmt + 14), ARG(5));
    if (ARG(5) & 0x00040000u) return 0;      /* WAVE_FORMAT_QUERY */
    if (ph) m_wr32(c, ph, 0x5000); return 0; }
static uint32_t w_waveOutPrepare(CPU *c) { uint32_t h = ARG(1); m_wr32(c, h + 16, m_rd32(c, h + 16) | 2); return 0; }
static uint32_t w_waveOutUnprepare(CPU *c) { uint32_t h = ARG(1); m_wr32(c, h + 16, m_rd32(c, h + 16) & ~2u); return 0; }
static uint32_t w_waveOutWrite(CPU *c) { uint32_t h = ARG(1); wave_note(c, m_rd32(c, h), m_rd32(c, h + 4), "waveOutWrite"); m_wr32(c, h + 16, (m_rd32(c, h + 16) | 1) & ~0u); return 0; }
/* sndPlaySoundA: the engine plays its sound effects (sword swings, hits, ...) with sndPlaySoundA(<WAV image in memory>, SND_ASYNC|SND_MEMORY [|SND_LOOP]),
 * and stops them with sndPlaySoundA(NULL, ...). Like Windows, only one such sound plays at a time: a new one replaces the previous one. */
#define SNDPLAY_ID 0x7F000001u
static int snd_parse_wav(const uint8_t *w, size_t n, const uint8_t **pcm, uint32_t *plen, int *ch, int *rate, int *bits) {
    if (n < 12 || memcmp(w, "RIFF", 4) || memcmp(w + 8, "WAVE", 4)) return 0;
    size_t p = 12; int have_fmt = 0; *ch = 1; *rate = 22050; *bits = 16;
    while (p + 8 <= n) {
        uint32_t sz = w[p + 4] | (w[p + 5] << 8) | (w[p + 6] << 16) | ((uint32_t)w[p + 7] << 24);
        if (!memcmp(w + p, "fmt ", 4) && sz >= 16 && p + 8 + 16 <= n) {
            uint16_t tag = w[p + 8] | (w[p + 9] << 8);
            if (tag != 1) return 0;   /* PCM only (the game's effects are 16-bit PCM) */
            *ch = w[p + 10] | (w[p + 11] << 8); *rate = w[p + 12] | (w[p + 13] << 8) | (w[p + 14] << 16) | (w[p + 15] << 24); *bits = w[p + 22] | (w[p + 23] << 8); have_fmt = 1;
        } else if (!memcmp(w + p, "data", 4)) {
            if (!have_fmt) return 0;
            size_t avail = n - (p + 8); if (sz > avail) sz = (uint32_t)avail;
            *pcm = w + p + 8; *plen = sz; return 1;
        }
        p += 8 + (size_t)sz + (sz & 1);
    }
    return 0;
}
static uint32_t w_sndPlaySoundA(CPU *c) {
    uint32_t p = ARG(0), fl = ARG(1);
    static int nlog = 0;
    if (!p) { host_sfx_stop(SNDPLAY_ID); if (nlog++ < 40) fprintf(stderr, "  [sndPlaySound] stop (flags=%x)\n", fl); return 1; }
    const uint8_t *pcm = NULL; uint32_t plen = 0; int ch = 1, rate = 22050, bits = 16; uint8_t *tmp = NULL; int ok = 0;
    if (fl & 4) {   /* SND_MEMORY: p points to a complete WAV image in guest memory */
        if ((uint64_t)p + 12 < c->memsz) {
            uint32_t riff = m_rd32(c, p + 4); size_t n = (size_t)riff + 8;
            if ((uint64_t)p + n > c->memsz) n = (size_t)(c->memsz - p);
            ok = snd_parse_wav(c->mem + p, n, &pcm, &plen, &ch, &rate, &bits);
        }
    } else {        /* file name */
        char path[1100];
        if (resolve_path(STR(p), path, sizeof path) == 1) {
            FILE *f = fopen(path, "rb");
            if (f) { fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
                if (n > 12 && n < (32 << 20) && (tmp = malloc((size_t)n)) && fread(tmp, 1, (size_t)n, f) == (size_t)n) ok = snd_parse_wav(tmp, (size_t)n, &pcm, &plen, &ch, &rate, &bits);
                fclose(f); }
        }
    }
    if (nlog++ < 40) fprintf(stderr, "  [sndPlaySound] %s flags=%x -> %s %d ch %d Hz %d bit %u bytes%s\n", (fl & 4) ? "<memory>" : STR(p), fl, ok ? "play" : "UNSUPPORTED", ch, rate, bits, plen, (fl & 8) ? " loop" : "");
    if (ok && plen) host_sfx_play(SNDPLAY_ID, pcm, plen, ch, rate, bits, (fl & 8) != 0, 0);
    free(tmp);
    return 1;
}
