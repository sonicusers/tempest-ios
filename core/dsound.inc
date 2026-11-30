/* ---- DirectSound HLE: secondary buffers live in guest memory; playback state is tracked against real time ---- */
enum { IF_DS = 14, IF_DSB = 15 };
static const char *DSN[] = {"QueryInterface","AddRef","Release","CreateSoundBuffer","GetCaps","DuplicateSoundBuffer","SetCooperativeLevel","Compact","GetSpeakerConfig","SetSpeakerConfig","Initialize"};
static const int   DSA[] = {3,1,1,4,2,3,3,1,2,2,2};
static const char *DBN[] = {"QueryInterface","AddRef","Release","GetCaps","GetCurrentPosition","GetFormat","GetVolume","GetPan","GetFrequency","GetStatus","Initialize","Lock","Play","SetCurrentPosition","SetFormat","SetVolume","SetPan","SetFrequency","Stop","Unlock","Restore"};
static const int   DBA[] = {3,1,1,2,3,4,2,2,2,2,3,8,4,2,2,2,2,2,1,5,1};
typedef struct { int used, primary, playing, looping; uint32_t buf, size, ch, rate, bits, start_ms, base_pos; int32_t vol; uint32_t freq; } DSB;
static DSB dsb[128]; static uint32_t ds_obj = 0; static int ds_ready = 0;
static void ds_build(CPU *c) {
    if (ds_ready) return; ds_ready = 1; IFN[IF_DS] = "IDirectSound"; IFN[IF_DSB] = "IDirectSoundBuffer";
    vt[IF_DS] = build_vtable(c, IF_DS, 11, DSN, DSA, 12); vt[IF_DSB] = build_vtable(c, IF_DSB, 21, DBN, DBA, 24);
}
static uint32_t ds_bps(DSB *b) { uint32_t v = b->rate * b->ch * (b->bits / 8); return v ? v : 1; }
static uint32_t ds_pos(DSB *b) {
    if (!b->playing) return b->base_pos;
    uint64_t adv = (uint64_t)(now_ms() - b->start_ms) * ds_bps(b) / 1000; uint64_t p = b->base_pos + adv;
    if (b->looping) return (uint32_t)(p % (b->size ? b->size : 1));
    return p >= b->size ? b->size : (uint32_t)p;
}
static void ds_update(DSB *b) { if (b->playing && !b->looping && ds_pos(b) >= b->size) { b->playing = 0; b->base_pos = 0; } }
static uint32_t com_ds(CPU *c, int iface, int idx) {
    uint32_t th = ARG(0);
    if (idx == 0) { m_wr32(c, ARG(2), th); return 0; }
    if (idx == 1) { uint32_t r = m_rd32(c, th + 4) + 1; m_wr32(c, th + 4, r); return r; }
    if (idx == 2) { uint32_t r = m_rd32(c, th + 4); if (r) r--; m_wr32(c, th + 4, r);
        if (r == 0 && iface == IF_DSB) { DSB *b = &dsb[m_rd32(c, th + 8)]; if (b->used) { host_sfx_stop(m_rd32(c, th + 8)); if (!b->primary) hp_free(c, b->buf); b->used = 0; hp_free(c, th); } }
        return r; }
    if (iface == IF_DS) switch (idx) {
        case 3: { // CreateSoundBuffer(desc, pp, outer)
            uint32_t d = ARG(1), fl = m_rd32(c, d + 4), bytes = m_rd32(c, d + 8), wf = m_rd32(c, d + 16);
            int i = 0; while (i < 128 && dsb[i].used) i++; if (i == 128) return 0x8878000Au;
            DSB *b = &dsb[i]; memset(b, 0, sizeof *b); b->used = 1; b->primary = (fl & 1) != 0; b->size = bytes; b->ch = 2; b->rate = 22050; b->bits = 16;
            if (wf) { b->ch = m_rd16(c, wf + 2); b->rate = m_rd32(c, wf + 4); b->bits = m_rd16(c, wf + 14); }
            if (!b->primary) b->buf = hp_alloc(c, bytes ? bytes : 16); else b->buf = hp_alloc(c, 64);
            uint32_t o = obj_new(c, IF_DSB, i); m_wr32(c, ARG(2), o);
            fprintf(stderr, "  [DS CreateSoundBuffer] %s flags=%x bytes=%u %uch %uHz %ubit -> %08x\n", b->primary ? "primary" : "secondary", fl, bytes, b->ch, b->rate, b->bits, o);
            return 0; }
        case 4: memset(c->mem + ARG(1), 0, m_rd32(c, ARG(1)) ? m_rd32(c, ARG(1)) : 96); return 0;
        case 5: { DSB *s = &dsb[m_rd32(c, ARG(1) + 8)]; int i = 0; while (i < 128 && dsb[i].used) i++; if (i == 128) return 0x8878000Au;
            DSB *b = &dsb[i]; *b = *s; b->playing = 0; b->buf = hp_alloc(c, s->size ? s->size : 16); memcpy(c->mem + b->buf, c->mem + s->buf, s->size);
            m_wr32(c, ARG(2), obj_new(c, IF_DSB, i)); return 0; }
        case 6: case 7: case 9: case 10: return 0;
        case 8: if (ARG(1)) m_wr32(c, ARG(1), 0); return 0;
    } else { DSB *b = &dsb[m_rd32(c, th + 8)]; ds_update(b); switch (idx) {
        case 3: memset(c->mem + ARG(1), 0, 20); m_wr32(c, ARG(1), 20); m_wr32(c, ARG(1) + 4, 0x80 | 0x2); m_wr32(c, ARG(1) + 8, b->size); return 0;
        case 4: if (ARG(1)) m_wr32(c, ARG(1), ds_pos(b)); if (ARG(2)) m_wr32(c, ARG(2), ds_pos(b)); return 0;
        case 5: { uint32_t f = ARG(1); if (f) { m_wr16(c, f, 1); m_wr16(c, f + 2, b->ch); m_wr32(c, f + 4, b->rate); m_wr32(c, f + 8, ds_bps(b)); m_wr16(c, f + 12, b->ch * b->bits / 8); m_wr16(c, f + 14, b->bits); m_wr16(c, f + 16, 0); } if (ARG(3)) m_wr32(c, ARG(3), 18); return 0; }
        case 6: m_wr32(c, ARG(1), (uint32_t)b->vol); return 0;
        case 7: m_wr32(c, ARG(1), 0); return 0;
        case 8: m_wr32(c, ARG(1), b->freq ? b->freq : b->rate); return 0;
        case 9: m_wr32(c, ARG(1), (b->playing ? 1 : 0) | (b->playing && b->looping ? 4 : 0)); return 0;
        case 10: return 0;
        case 11: { // Lock(offset, bytes, p1, n1, p2, n2, flags)
            uint32_t off = ARG(1), n = ARG(2); if (ARG(7) & 2) n = b->size;   /* DSBLOCK_ENTIREBUFFER */
            if (b->primary) { m_wr32(c, ARG(3), b->buf); m_wr32(c, ARG(4), 0); if (ARG(5)) m_wr32(c, ARG(5), 0); if (ARG(6)) m_wr32(c, ARG(6), 0); return 0; }
            if (off >= b->size) off = 0; uint32_t n1 = n, n2 = 0;
            if (off + n > b->size) { n1 = b->size - off; n2 = n - n1; if (n2 > off) n2 = off; }
            m_wr32(c, ARG(3), b->buf + off); m_wr32(c, ARG(4), n1);
            if (ARG(5)) m_wr32(c, ARG(5), n2 ? b->buf : 0); if (ARG(6)) m_wr32(c, ARG(6), n2); return 0; }
        case 12: { // Play(res1, res2, flags)
            if (b->primary) return 0; b->looping = (ARG(3) & 1) != 0;
            { static int npl = 0; if (npl++ < 60) fprintf(stderr, "  [DS Play] buf=%08x %u bytes %uch %uHz %ubit%s vol=%d %s\n", th, b->size, b->ch, b->rate, b->bits, b->looping ? " loop" : "", b->vol, b->playing ? "(already playing, ignored)" : ""); }
            if (!b->playing) { b->playing = 1; b->start_ms = now_ms(); if (!b->looping && b->base_pos == 0) wave_note(c, b->buf, b->size, "DS Play"); host_sfx_play(m_rd32(c, th + 8), c->mem + b->buf, b->size, b->ch, b->rate, b->bits, b->looping, b->vol); }
            return 0; }
        case 13: b->base_pos = ARG(1); b->start_ms = now_ms();
            if (b->playing && !b->primary && ARG(1) == 0) { static int nrs = 0; if (nrs++ < 30) fprintf(stderr, "  [DS SetCurrentPosition(0) while playing] restart buf=%08x\n", th); host_sfx_play(m_rd32(c, th + 8), c->mem + b->buf, b->size, b->ch, b->rate, b->bits, b->looping, b->vol); }
            return 0;
        case 14: return 0;
        case 15: b->vol = (int32_t)ARG(1); return 0;
        case 16: return 0;
        case 17: b->freq = ARG(1); return 0;
        case 18: b->base_pos = ds_pos(b); b->playing = 0; host_sfx_stop(m_rd32(c, th + 8)); return 0;
        case 19: return 0;
        case 20: return 0;
    } }
    { static int nlog = 0; if (nlog++ < 30) fprintf(stderr, "[DS unimplemented] %s this=%08x args %08x %08x %08x\n", cur->name, th, ARG(1), ARG(2), ARG(3)); }
    if (!trace_mode) c->halted = 3; return 0;
}
static uint32_t h_DirectSoundCreate(CPU *c) {
    ds_build(c); if (!ds_obj) ds_obj = obj_new(c, IF_DS, 0); m_wr32(c, ARG(1), ds_obj); fprintf(stderr, "  [DirectSoundCreate] -> %08x\n", ds_obj); return 0;
}
