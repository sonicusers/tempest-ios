/* ---- USER32/GDI32 window HLE ---- */
static uint32_t wndproc = 0, hwnd_cur = 0x00050001;
#define NEST_RET 0x2F0FFFE0u
#define MQ 256
static struct { uint32_t msg, w, l; } mq[MQ]; static int mq_h = 0, mq_t = 0;
static void post_msg(uint32_t msg, uint32_t w, uint32_t l) { int n = (mq_t + 1) % MQ; if (n == mq_h) return; mq[mq_t].msg = msg; mq[mq_t].w = w; mq[mq_t].l = l; mq_t = n; }
static int mouse_x = 320, mouse_y = 240;
static uint8_t keys[256]; static int tap[256];
static int MapScan(int vk) { return vk == 27 ? 1 : vk == 13 ? 28 : vk == 32 ? 57 : (vk & 0x7F); }

static uint32_t call_guest_nested(CPU *c, uint32_t fn, int nargs, const uint32_t *args) {
    uint32_t sp = c->r[ESP], eip = c->eip, stop = c->stop_eip; uint32_t saved[8]; memcpy(saved, c->r, sizeof saved);
    for (int i = nargs - 1; i >= 0; i--) { c->r[ESP] -= 4; m_wr32(c, c->r[ESP], args[i]); }
    c->r[ESP] -= 4; m_wr32(c, c->r[ESP], NEST_RET);
    c->eip = fn; c->stop_eip = NEST_RET; c->halted = 0; int ns = c->nosched; c->nosched = 1;
    cpu_run(c, 200000000ull); c->nosched = ns;
    uint32_t ret = c->r[EAX]; int h = c->halted;
    c->stop_eip = stop; if (h == 1) c->halted = 0;
    uint32_t edi = saved[EDI], esi = saved[ESI], ebx = saved[EBX], ebp = saved[EBP]; (void)edi; (void)esi; (void)ebx; (void)ebp;
    memcpy(c->r, saved, sizeof saved); c->r[ESP] = sp; c->eip = eip;
    return ret;
}
static uint32_t u_GetActiveWindow(CPU *c) { (void)c; return hwnd_cur; }
static uint32_t u_GetCursorPos(CPU *c) { m_wr32(c, ARG(0), mouse_x); m_wr32(c, ARG(0) + 4, mouse_y); return 1; }
static uint32_t u_ClientToScreen(CPU *c) { (void)c; return 1; }
static uint32_t u_OffsetRect(CPU *c) { uint32_t r = ARG(0); int dx = (int)ARG(1), dy = (int)ARG(2);
    m_wr32(c, r, m_rd32(c, r) + dx); m_wr32(c, r + 4, m_rd32(c, r + 4) + dy); m_wr32(c, r + 8, m_rd32(c, r + 8) + dx); m_wr32(c, r + 12, m_rd32(c, r + 12) + dy); return 1; }
static uint32_t u_SetRect(CPU *c) { for (int i = 0; i < 4; i++) m_wr32(c, ARG(0) + 4 * i, ARG(1 + i)); return 1; }
static uint32_t u_GetKeyboardState(CPU *c);
static uint32_t u_SetWindowLongA(CPU *c) { if ((int)ARG(1) == -4) { uint32_t old = wndproc; wndproc = ARG(2); return old; } return 0; }
static uint32_t u_PeekMessageA(CPU *c) {
    if (mq_h == mq_t) return 0;
    uint32_t m = ARG(0); memset(c->mem + m, 0, 28);
    m_wr32(c, m, hwnd_cur); m_wr32(c, m + 4, mq[mq_h].msg); m_wr32(c, m + 8, mq[mq_h].w); m_wr32(c, m + 12, mq[mq_h].l);
    if (ARG(4) & 1) mq_h = (mq_h + 1) % MQ; return 1;
}
static uint32_t u_GetMessageA(CPU *c) {
    if (mq_h == mq_t) { uint32_t m0 = ARG(0); memset(c->mem + m0, 0, 28); m_wr32(c, m0, hwnd_cur); struct timespec ts = { 0, 2000000 }; nanosleep(&ts, NULL); return 1; }
    uint32_t m = ARG(0); memset(c->mem + m, 0, 28);
    m_wr32(c, m, hwnd_cur); m_wr32(c, m + 4, mq[mq_h].msg); m_wr32(c, m + 8, mq[mq_h].w); m_wr32(c, m + 12, mq[mq_h].l);
    mq_h = (mq_h + 1) % MQ; return 1;
}
static uint32_t u_DispatchMessageA(CPU *c) {
    uint32_t m = ARG(0); if (!wndproc) return 0;
    uint32_t a[4] = { m_rd32(c, m), m_rd32(c, m + 4), m_rd32(c, m + 8), m_rd32(c, m + 12) };
    return call_guest_nested(c, wndproc, 4, a);
}
static uint32_t u_MessageBoxA(CPU *c) { fprintf(stderr, "[MessageBox] %s: %s\n", STR(ARG(2)), STR(ARG(1))); return 1; }
static uint32_t u_wvsprintfA(CPU *c) {
    uint32_t out = ARG(0); const char *f = STR(ARG(1)); uint32_t va = ARG(2); char *o = (char *)c->mem + out; char tmp[64];
    while (*f) {
        if (*f != '%') { *o++ = *f++; continue; }
        f++; char spec[16]; int k = 0; spec[k++] = '%';
        while (*f && strchr("-+ #0123456789.l", *f) && k < 12) { if (*f != 'l') spec[k++] = *f; f++; }
        char ty = *f ? *f++ : 0;
        if (ty == 's') { const char *s = STR(m_rd32(c, va)); va += 4; spec[k++] = 's'; spec[k] = 0; o += sprintf(o, spec, s); }
        else if (ty == 'c') { *o++ = (char)m_rd32(c, va); va += 4; }
        else if (ty == '%') *o++ = '%';
        else if (ty) { spec[k++] = ty; spec[k] = 0; uint32_t v = m_rd32(c, va); va += 4; snprintf(tmp, sizeof tmp, spec, v); strcpy(o, tmp); o += strlen(tmp); }
    }
    *o = 0; return (uint32_t)(o - ((char *)c->mem + out));
}
static uint32_t u_GetAsyncKeyState(CPU *c) { uint32_t k = ARG(0) & 255; return keys[k] ? 0x8001 : 0; }
static uint32_t u_one(CPU *c) { (void)c; return 1; }
static uint32_t g_handle(CPU *c) { (void)c; return 0x7000 + (cur->nargs); }
static uint32_t t_GetLocalTime(CPU *c) { uint32_t p = ARG(0); memset(c->mem + p, 0, 16); m_wr16(c, p, 2026); m_wr16(c, p + 2, 11); m_wr16(c, p + 6, 26); m_wr16(c, p + 8, 12); return 0; }

/* ---- scripted / injected input: TMU_INPUT="frame:kind:a:b;..." kinds: md(x,y) mu(x,y) mm(x,y) kd(vk) ku(vk) ---- */
typedef struct { int frame; char kind[3]; int a, b; int done; } InEv;
static InEv inev[256]; static int ninev = 0;
static void input_parse(void) {
    const char *e = getenv("TMU_INPUT"); if (!e) return;
    char *s = strdup(e), *save = NULL;
    for (char *tok = strtok_r(s, ";", &save); tok && ninev < 256; tok = strtok_r(NULL, ";", &save)) {
        InEv *v = &inev[ninev]; memset(v, 0, sizeof *v); char k[8] = {0};
        if (sscanf(tok, "%d:%7[^:]:%d:%d", &v->frame, k, &v->a, &v->b) >= 2) { memcpy(v->kind, k, 2); ninev++; }
    }
    free(s);
}
void input_tick(int frame) {
    { static int da = -1; if (da < 0) da = getenv("TMU_DUMP_AT") ? atoi(getenv("TMU_DUMP_AT")) : 0; if (da && frame == da) dump_req = 1; }
    for (int i = 0; i < ninev; i++) {
        InEv *v = &inev[i]; if (v->done || frame < v->frame) continue; v->done = 1;
        if (!strcmp(v->kind, "md") || !strcmp(v->kind, "mu") || !strcmp(v->kind, "mm")) {
            mouse_x = v->a; mouse_y = v->b; uint32_t l = (uint32_t)((v->b << 16) | (v->a & 0xFFFF));
            if (v->kind[1] == 'd') { keys[1] = 1; post_msg(0x201, 1, l); } else if (v->kind[1] == 'u') { keys[1] = 0; post_msg(0x202, 0, l); } else post_msg(0x200, keys[1] ? 1 : 0, l);
        } else if (!strcmp(v->kind, "kd")) { keys[v->a & 255] = 1; post_msg(0x100, v->a, 1 | (MapScan(v->a) << 16)); }
        else if (!strcmp(v->kind, "kt")) { keys[v->a & 255] = 1; tap[v->a & 255] = v->b ? v->b : 6; }
        else if (!strcmp(v->kind, "ku")) { keys[v->a & 255] = 0; post_msg(0x101, v->a, 0xC0000001u | (MapScan(v->a) << 16)); }
        fprintf(stderr, "  [input] frame %d: %s %d %d\n", frame, v->kind, v->a, v->b);
    }
}

static uint32_t u_GetKeyboardState(CPU *c) { for (int i = 0; i < 256; i++) { c->mem[ARG(0) + i] = keys[i] ? 0x80 : 0; if (tap[i] && --tap[i] == 0) keys[i] = 0; } return 1; }
