// Tempest HLE runner (milestone 1): PE loader + minimal Win32 HLE on top of x86.c
#define _GNU_SOURCE
#include "x86.h"
#include "host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>

#define MEMSZ      0x30000000u
#define DLL_BASE   0x10000000u
#define HEAP_BASE  0x20000000u
#define STACK_TOP  0x2EFF0000u
#define STACK_SIZE 0x00100000u
#define TEB_ADDR   0x2F010000u
#define PEB_ADDR   0x2F020000u
#define STRS_ADDR  0x2F030000u
#define STUB_BASE  0x2F100000u
#define STUB_MAX   4096
#define RET_MAGIC  0x2F0FFFF0u

static CPU cpu;
static int trace_mode;
static uint32_t heap_ptr = HEAP_BASE;
static uint32_t last_error = 0;
static uint32_t tls_next = 0, tls_val[64];
static uint32_t cmdline_ptr, env_a_ptr, env_w_ptr, exe_name_ptr;
static int verbose = 0;

typedef uint32_t (*hfn)(CPU *);
typedef struct { char dll[24]; char name[64]; hfn fn; int nargs; int known; int cookie; } Imp;
static Imp imps[STUB_MAX];
static int nimps = 0;
static Imp *cur = NULL;
static volatile int dump_req = 0;
static int ring_idx[64]; static uint32_t ring_ret[64]; static unsigned ring_n = 0;
static void maybe_dump(CPU *c);

#define ARG(n) m_rd32(c, c->r[ESP] + 4 + 4 * (n))
#define STR(a) ((const char *)(c->mem + (a)))

static uint32_t galloc(uint32_t size, uint32_t align) {
    heap_ptr = (heap_ptr + align - 1) & ~(align - 1);
    uint32_t p = heap_ptr; heap_ptr += size;
    if (heap_ptr >= STACK_TOP - STACK_SIZE) { fprintf(stderr, "guest out of memory\n"); exit(2); }
    return p;
}
/* size-class allocator with free lists so repeated create/destroy does not exhaust the guest arena */
static uint32_t bucket_size(uint32_t n) {
    if (n <= 1024) return (n + 15) & ~15u;
    uint32_t b = 2048; while (b < n) b <<= 1; return b;
}
static uint32_t free_list[64];  /* index = log2 class id */
static int bucket_idx(uint32_t b) { return b <= 1024 ? (int)(b / 16) : 64 + __builtin_ctz(b); }
static uint32_t fl_small[65], fl_big[32];
static uint32_t *fl_slot(uint32_t b) { return b <= 1024 ? &fl_small[b / 16] : &fl_big[__builtin_ctz(b)]; }
static uint32_t hp_alloc(CPU *c, uint32_t size) {
    uint32_t b = bucket_size(size ? size : 1); uint32_t *fl = fl_slot(b); uint32_t p;
    if (*fl) { p = *fl; *fl = m_rd32(c, p); memset(c->mem + p, 0, b); }
    else p = galloc(b + 16, 16) + 16;
    m_wr32(c, p - 4, size); m_wr32(c, p - 8, b); return p;
}
static void hp_free(CPU *c, uint32_t p) {
    if (!p) return; uint32_t b = m_rd32(c, p - 8); if (!b || (b > 1024 && (b & (b - 1)))) return;
    uint32_t *fl = fl_slot(b); m_wr32(c, p, *fl); *fl = p;
}
/* ---------- kernel32-ish ---------- */
static uint32_t h_GetVersionExA(CPU *c) { uint32_t p = ARG(0); m_wr32(c, p + 4, 5); m_wr32(c, p + 8, 1); m_wr32(c, p + 12, 2600); m_wr32(c, p + 16, 2); return 1; }
static uint32_t h_HeapCreate(CPU *c) { (void)c; return 0x00500000; }
static uint32_t h_ret1(CPU *c) { (void)c; return 1; }
static uint32_t h_ret0(CPU *c) { (void)c; return 0; }
static uint32_t h_HeapFree(CPU *c) { hp_free(c, ARG(2)); return 1; }
static uint32_t h_GlobalFree(CPU *c) { hp_free(c, ARG(0)); return 0; }
static uint32_t h_HeapAlloc(CPU *c) { return hp_alloc(c, ARG(2)); }
static uint32_t h_HeapReAlloc(CPU *c) {
    uint32_t p = ARG(2), sz = ARG(3); uint32_t n = hp_alloc(c, sz);
    if (p) { uint32_t o = m_rd32(c, p - 4); memcpy(c->mem + n, c->mem + p, o < sz ? o : sz); hp_free(c, p); } return n; }
static uint32_t h_HeapSize(CPU *c) { return m_rd32(c, ARG(2) - 4); }
static uint32_t h_GlobalAlloc(CPU *c) { return hp_alloc(c, ARG(1)); }
static uint32_t h_arg0(CPU *c) { return ARG(0); }
static uint32_t h_VirtualAlloc(CPU *c) {
    uint32_t a = ARG(0), sz = ARG(1);
    if (a) return a;
    return galloc((sz + 0xFFF) & ~0xFFFu, 0x10000);
}
static uint32_t h_VirtualQuery(CPU *c) {
    uint32_t a = ARG(0), b = ARG(1);
    m_wr32(c, b, a & ~0xFFFu); m_wr32(c, b + 4, a & ~0xFFFu); m_wr32(c, b + 8, 4); m_wr32(c, b + 12, 0x1000);
    m_wr32(c, b + 16, 0x1000); m_wr32(c, b + 20, 4); m_wr32(c, b + 24, 0x20000); return 28; }
static uint32_t h_VirtualProtect(CPU *c) { if (ARG(3)) m_wr32(c, ARG(3), 4); return 1; }
static uint32_t h_GetCurrentProcess(CPU *c) { (void)c; return 0xFFFFFFFFu; }
static uint32_t h_GetPid(CPU *c) { (void)c; return 1234; }
static uint32_t h_GetTid(CPU *c) { (void)c; return 1; }
static uint32_t h_GetLastError(CPU *c) { (void)c; return last_error; }
static uint32_t h_SetLastError(CPU *c) { last_error = ARG(0); return 0; }
static uint32_t h_TlsAlloc(CPU *c) { (void)c; return tls_next++; }
static uint32_t h_TlsGetValue(CPU *c) { uint32_t i = ARG(0); return i < 64 ? tls_val[i] : 0; }
static uint32_t h_TlsSetValue(CPU *c) { uint32_t i = ARG(0); if (i < 64) tls_val[i] = ARG(1); return 1; }
static uint32_t h_GetStartupInfoA(CPU *c) { uint32_t p = ARG(0); memset(c->mem + p, 0, 68); m_wr32(c, p, 68); return 0; }
static uint32_t h_GetCommandLineA(CPU *c) { (void)c; return cmdline_ptr; }
static uint32_t h_GetEnvA(CPU *c) { (void)c; return env_a_ptr; }
static uint32_t h_GetEnvW(CPU *c) { (void)c; return env_w_ptr; }
static uint32_t h_GetModuleFileNameA(CPU *c) {
    uint32_t buf = ARG(1), sz = ARG(2); const char *s = STR(exe_name_ptr); uint32_t n = (uint32_t)strlen(s);
    if (n + 1 > sz) n = sz - 1; memcpy(c->mem + buf, s, n); c->mem[buf + n] = 0; return n; }
static uint32_t h_GetModuleHandleA(CPU *c) { uint32_t p = ARG(0); if (!p) return 0x00400000; return STR(p)[0] ? DLL_BASE : 0x00400000; }
static uint32_t h_GetStdHandle(CPU *c) { return 0x100 + (ARG(0) & 7); }
static uint32_t h_GetFileType(CPU *c) { (void)c; return 2; }
static uint32_t h_SetHandleCount(CPU *c) { return ARG(0); }
static uint32_t h_GetCPInfo(CPU *c) { uint32_t p = ARG(1); memset(c->mem + p, 0, 20); m_wr32(c, p, 2); c->mem[p + 4] = '?'; c->mem[p + 6] = 0x81; c->mem[p + 7] = 0xFE; return 1; }
static uint32_t h_949(CPU *c) { (void)c; return 949; }
static uint32_t h_GetStringTypeA(CPU *c) {
    uint32_t src = ARG(2); int n = (int)ARG(3); uint32_t dst = ARG(4);
    if (n < 0) n = (int)strlen(STR(src)) + 1;
    for (int i = 0; i < n; i++) {
        uint8_t ch = c->mem[src + i]; uint16_t t = 0;
        if (ch >= 'A' && ch <= 'Z') t |= 0x1 | 0x100; if (ch >= 'a' && ch <= 'z') t |= 0x2 | 0x100;
        if (ch >= '0' && ch <= '9') t |= 0x4 | 0x80; if (ch == ' ' || (ch >= 9 && ch <= 13)) t |= 0x8;
        if ((ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f')) t |= 0x80;
        if (ch < 32 || ch == 127) t |= 0x20; if (ch == ' ' || ch == 9) t |= 0x40;
        if (ch > 32 && ch < 127 && !(t & (0x100 | 0x4))) t |= 0x10;
        m_wr16(c, dst + 2 * i, t);
    }
    return 1; }
static uint32_t h_GetStringTypeW(CPU *c) {
    uint32_t src = ARG(1); int n = (int)ARG(2); uint32_t dst = ARG(3);
    if (n < 0) { n = 0; while (m_rd16(c, src + 2 * n)) n++; n++; }
    for (int i = 0; i < n; i++) {
        uint16_t ch = m_rd16(c, src + 2 * i), t = 0;
        if (ch >= 'A' && ch <= 'Z') t |= 0x1 | 0x100; if (ch >= 'a' && ch <= 'z') t |= 0x2 | 0x100;
        if (ch >= '0' && ch <= '9') t |= 0x4 | 0x80; if (ch == ' ' || (ch >= 9 && ch <= 13)) t |= 0x8;
        if (ch < 32) t |= 0x20;
        m_wr16(c, dst + 2 * i, t);
    }
    return 1; }
static uint32_t h_LCMapStringA(CPU *c) {
    uint32_t fl = ARG(1), src = ARG(2); int n = (int)ARG(3); uint32_t dst = ARG(4); int dn = (int)ARG(5);
    if (n < 0) n = (int)strlen(STR(src)) + 1;
    if (!dn) return n;
    for (int i = 0; i < n && i < dn; i++) { uint8_t ch = c->mem[src + i];
        if ((fl & 0x200) && ch >= 'a' && ch <= 'z') ch -= 32; if ((fl & 0x100) && ch >= 'A' && ch <= 'Z') ch += 32; c->mem[dst + i] = ch; }
    return n; }
static uint32_t h_LCMapStringW(CPU *c) {
    uint32_t fl = ARG(1), src = ARG(2); int n = (int)ARG(3); uint32_t dst = ARG(4); int dn = (int)ARG(5);
    if (n < 0) { n = 0; while (m_rd16(c, src + 2 * n)) n++; n++; }
    if (!dn) return n;
    for (int i = 0; i < n && i < dn; i++) { uint16_t ch = m_rd16(c, src + 2 * i);
        if ((fl & 0x200) && ch >= 'a' && ch <= 'z') ch -= 32; if ((fl & 0x100) && ch >= 'A' && ch <= 'Z') ch += 32; m_wr16(c, dst + 2 * i, ch); }
    return n; }
static uint32_t h_WideCharToMultiByte(CPU *c) {
    uint32_t src = ARG(2); int n = (int)ARG(3); uint32_t dst = ARG(4); int dn = (int)ARG(5);
    if (n < 0) { n = 0; while (m_rd16(c, src + 2 * n)) n++; n++; }
    if (!dn) return n;
    for (int i = 0; i < n && i < dn; i++) { uint16_t ch = m_rd16(c, src + 2 * i); c->mem[dst + i] = ch < 0x80 ? (uint8_t)ch : '?'; }
    return n; }
static uint32_t h_MultiByteToWideChar(CPU *c) {
    uint32_t src = ARG(2); int n = (int)ARG(3); uint32_t dst = ARG(4); int dn = (int)ARG(5);
    if (n < 0) n = (int)strlen(STR(src)) + 1;
    if (!dn) return n;
    for (int i = 0; i < n && i < dn; i++) m_wr16(c, dst + 2 * i, c->mem[src + i]);
    return n; }
static uint32_t h_ExitProcess(CPU *c) { fprintf(stderr, "[ExitProcess %u] after %llu instrs\n", ARG(0), (unsigned long long)c->icount); c->halted = 3; return 0; }
/* Game clock with a speed multiplier (turbo): the engine's timers, animations and text typing all run N times faster.
 * guest = g0 + (real - r0) * speed. A speed change requested by the UI is applied here, on the game thread. */
static volatile int g_speed_req = 1; static int g_speed = 1, g_tinit = 0; static uint32_t g_r0, g_g0;
static uint32_t real_ms_raw(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
static uint32_t guest_ms(void) {
    uint32_t r = real_ms_raw();
    if (!g_tinit) { g_tinit = 1; g_r0 = r; g_g0 = r; }
    if (g_speed_req != g_speed) { g_g0 += (r - g_r0) * (uint32_t)g_speed; g_r0 = r; g_speed = g_speed_req; }
    return g_g0 + (r - g_r0) * (uint32_t)g_speed;
}
static uint32_t h_GetTickCount(CPU *c) { (void)c; return guest_ms(); }
static uint32_t h_QPC(CPU *c) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); uint64_t v = (uint64_t)guest_ms() * 1000u + (uint64_t)(t.tv_nsec / 1000 % 1000); m_wr32(c, ARG(0), (uint32_t)v); m_wr32(c, ARG(0) + 4, (uint32_t)(v >> 32)); return 1; }
static uint32_t h_GetSystemTimeAsFileTime(CPU *c) { uint64_t v = 132000000000000000ull; m_wr32(c, ARG(0), (uint32_t)v); m_wr32(c, ARG(0) + 4, (uint32_t)(v >> 32)); return 0; }
static uint32_t h_GetTimeZoneInformation(CPU *c) { memset(c->mem + ARG(0), 0, 172); return 0; }
static uint32_t h_GetSystemInfo(CPU *c) { uint32_t p = ARG(0); memset(c->mem + p, 0, 36); m_wr32(c, p + 4, 4096); m_wr32(c, p + 8, 0x10000); m_wr32(c, p + 12, 0x7FFEFFFF); m_wr32(c, p + 20, 1); m_wr32(c, p + 24, 586); m_wr32(c, p + 28, 0x10000); return 0; }
static uint32_t h_OutputDebugStringA(CPU *c) { fprintf(stderr, "[dbg] %s\n", STR(ARG(0))); return 0; }
static uint32_t h_lstrlenA(CPU *c) { return (uint32_t)strlen(STR(ARG(0))); }
static uint32_t h_lstrcpyA(CPU *c) { strcpy((char *)c->mem + ARG(0), STR(ARG(1))); return ARG(0); }
static uint32_t h_lstrcmpiA(CPU *c) { return (uint32_t)strcasecmp(STR(ARG(0)), STR(ARG(1))); }
static uint32_t h_GetProcAddress(CPU *c) { fprintf(stderr, "[GetProcAddress %s]\n", STR(ARG(1))); return 0; }

#include "ddraw.inc"
#include "fileio.inc"
#include "window.inc"

/* ---- guest threads: cooperative/time-sliced on the single interpreter ---- */
typedef struct { int used, alive, suspended; uint32_t wake; uint32_t r[8], eip, eflags, fs; double st[8]; int top; uint16_t fsw, fcw; } Thr;
static Thr thr[16]; static int cur_thr = 0;
#define THREAD_RET 0x2F0FFFD0u
static uint32_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
static void thr_save(CPU *c, Thr *t) { memcpy(t->r, c->r, sizeof t->r); t->eip = c->eip; t->eflags = c->eflags; t->fs = c->fs_base; memcpy(t->st, c->st, sizeof t->st); t->top = c->top; t->fsw = c->fsw; t->fcw = c->fcw; }
static void thr_load(CPU *c, Thr *t) { memcpy(c->r, t->r, sizeof t->r); c->eip = t->eip; c->eflags = t->eflags; c->fs_base = t->fs; memcpy(c->st, t->st, sizeof c->st); c->top = t->top; c->fsw = t->fsw; c->fcw = t->fcw; }
static int thr_runnable(Thr *t, uint32_t now) { return t->used && t->alive && !t->suspended && (int32_t)(now - t->wake) >= 0; }
static void maybe_dump(CPU *c) {
    if (!dump_req) return; dump_req = 0;
    fprintf(stderr, "=== STATE DUMP ===  instrs=%llu halted=%d thread=%d\n", (unsigned long long)c->icount, c->halted, cur_thr);
    fprintf(stderr, "EAX=%08x ECX=%08x EDX=%08x EBX=%08x ESP=%08x EBP=%08x ESI=%08x EDI=%08x EIP=%08x FL=%03x\n", c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->eip, c->eflags);
    fprintf(stderr, "code @eip:"); for (int i = 0; i < 12; i++) fprintf(stderr, " %02x", m_rd8(c, c->eip + i)); fprintf(stderr, "\nstack:"); for (int i = 0; i < 12; i++) fprintf(stderr, " %08x", m_rd32(c, c->r[ESP] + 4 * i)); fprintf(stderr, "\n");
    for (int i = 0; i < 16; i++) if (thr[i].used) fprintf(stderr, "thread %d: alive=%d suspended=%d wake_in=%d ms eip=%08x\n", i, thr[i].alive, thr[i].suspended, (int)(thr[i].wake - now_ms()), i == cur_thr ? c->eip : thr[i].eip);
    fprintf(stderr, "last HLE calls (oldest first):\n");
    for (int i = 32; i >= 1; i--) { unsigned n = ring_n - i; if (ring_n < (unsigned)i) continue; int ix = ring_idx[n & 63]; if (ix >= 0 && ix < nimps) fprintf(stderr, "  %s!%s  ret=%08x\n", imps[ix].dll, imps[ix].name, ring_ret[n & 63]); }
    fprintf(stderr, "=== END DUMP ===\n"); fflush(stderr);
}
static void do_sched(CPU *c, int reason) {
    if (dump_req) maybe_dump(c);
    if (reason == 2) { thr[cur_thr].alive = 0; fprintf(stderr, "  [thread %d finished]\n", cur_thr); }
    else thr_save(c, &thr[cur_thr]);
    for (;;) {
        uint32_t now = now_ms(); int pick = -1;
        for (int i = 1; i <= 16; i++) { int k = (cur_thr + i) % 16; if (thr_runnable(&thr[k], now)) { pick = k; break; } }
        if (pick < 0) {
            uint32_t best = 0; int have = 0;
            for (int k = 0; k < 16; k++) if (thr[k].used && thr[k].alive && !thr[k].suspended) { uint32_t d = thr[k].wake - now; if (!have || d < best) { best = d; have = 1; } }
            if (!have) { fprintf(stderr, "[all threads finished/suspended]\n"); c->halted = 3; return; }
            struct timespec ts = { best / 1000, (long)(best % 1000) * 1000000L }; nanosleep(&ts, NULL); continue;
        }
        cur_thr = pick; thr_load(c, &thr[pick]); return;
    }
}
static uint32_t h_CreateThread(CPU *c) {
    int i = 1; while (i < 16 && thr[i].used && thr[i].alive) i++;
    if (i >= 16) return 0;
    uint32_t stack = galloc(0x40000, 0x1000), teb = TEB_ADDR + 0x1000 * i;
    memset(c->mem + teb, 0, 0x800);
    m_wr32(c, teb, 0xFFFFFFFFu); m_wr32(c, teb + 4, stack + 0x40000); m_wr32(c, teb + 8, stack); m_wr32(c, teb + 0x18, teb);
    m_wr32(c, teb + 0x20, 1234); m_wr32(c, teb + 0x24, 100 + i); m_wr32(c, teb + 0x2C, TEB_ADDR + 0x700); m_wr32(c, teb + 0x30, PEB_ADDR);
    Thr *t = &thr[i]; memset(t, 0, sizeof *t); t->used = 1; t->alive = 1; t->suspended = (ARG(4) & 4) != 0; t->fcw = 0x37F; t->eflags = 2; t->fs = teb;
    uint32_t sp = stack + 0x40000 - 16; sp -= 4; m_wr32(c, sp, ARG(3)); sp -= 4; m_wr32(c, sp, THREAD_RET);
    t->r[ESP] = sp; t->eip = ARG(2);
    if (ARG(5)) m_wr32(c, ARG(5), 100 + i);
    fprintf(stderr, "  [CreateThread] #%d entry=%08x param=%08x%s\n", i, ARG(2), ARG(3), t->suspended ? " (suspended)" : "");
    return 0x3000 + i;
}
static Thr *thr_of(uint32_t h) { return (h >= 0x3001 && h < 0x3010 && thr[h - 0x3000].used) ? &thr[h - 0x3000] : NULL; }
static uint32_t h_ResumeThread(CPU *c) { Thr *t = thr_of(ARG(0)); if (!t) return 0xFFFFFFFFu; t->suspended = 0; return 1; }
static uint32_t h_SuspendThread(CPU *c) { Thr *t = thr_of(ARG(0)); if (!t) return 0xFFFFFFFFu; t->suspended = 1; if (t == &thr[cur_thr]) c->yield = 1; return 0; }
static uint32_t h_TerminateThread(CPU *c) { Thr *t = thr_of(ARG(0)); if (!t) return 0; t->alive = 0; return 1; }
static uint32_t h_ExitThread(CPU *c) { thr[cur_thr].alive = 0; c->yield = 1; return 0; }
static uint32_t h_Sleep2(CPU *c) { uint32_t ms = ARG(0); if (ms && g_speed > 1) { ms /= (uint32_t)g_speed; if (!ms) ms = 1; } thr[cur_thr].wake = now_ms() + ms; c->yield = 1; return 0; }
#include "dshow.inc"
#include "audio.inc"
#include "dsound.inc"
#include "native.inc"
#include "gdi.inc"

static struct { const char *name; int nargs; hfn fn; } H[] = {
    {"GetVersionExA", 1, h_GetVersionExA}, {"HeapCreate", 3, h_HeapCreate}, {"HeapDestroy", 1, h_ret1},
    {"HeapAlloc", 3, h_HeapAlloc}, {"HeapFree", 3, h_HeapFree}, {"HeapReAlloc", 4, h_HeapReAlloc}, {"HeapSize", 3, h_HeapSize},
    {"GlobalAlloc", 2, h_GlobalAlloc}, {"GlobalFree", 1, h_GlobalFree}, {"GlobalLock", 1, h_arg0}, {"GlobalUnlock", 1, h_ret1}, {"GlobalHandle", 1, h_arg0},
    {"VirtualAlloc", 4, h_VirtualAlloc}, {"VirtualFree", 3, h_ret1}, {"VirtualQuery", 3, h_VirtualQuery}, {"VirtualProtect", 4, h_VirtualProtect},
    {"GetCurrentProcess", 0, h_GetCurrentProcess}, {"GetCurrentProcessId", 0, h_GetPid}, {"GetCurrentThreadId", 0, h_GetTid},
    {"GetLastError", 0, h_GetLastError}, {"SetLastError", 1, h_SetLastError},
    {"TlsAlloc", 0, h_TlsAlloc}, {"TlsFree", 1, h_ret1}, {"TlsGetValue", 1, h_TlsGetValue}, {"TlsSetValue", 2, h_TlsSetValue},
    {"GetStartupInfoA", 1, h_GetStartupInfoA}, {"GetCommandLineA", 0, h_GetCommandLineA},
    {"GetEnvironmentStrings", 0, h_GetEnvA}, {"GetEnvironmentStringsW", 0, h_GetEnvW},
    {"FreeEnvironmentStringsA", 1, h_ret1}, {"FreeEnvironmentStringsW", 1, h_ret1},
    {"GetModuleFileNameA", 3, h_GetModuleFileNameA}, {"GetModuleHandleA", 1, h_GetModuleHandleA},
    {"GetStdHandle", 1, h_GetStdHandle}, {"SetStdHandle", 2, h_ret1}, {"GetFileType", 1, h_GetFileType}, {"SetHandleCount", 1, h_SetHandleCount},
    {"SetUnhandledExceptionFilter", 1, h_ret0}, {"GetCPInfo", 2, h_GetCPInfo}, {"GetACP", 0, h_949}, {"GetOEMCP", 0, h_949},
    {"GetStringTypeA", 5, h_GetStringTypeA}, {"GetStringTypeW", 4, h_GetStringTypeW},
    {"LCMapStringA", 6, h_LCMapStringA}, {"LCMapStringW", 6, h_LCMapStringW},
    {"WideCharToMultiByte", 8, h_WideCharToMultiByte}, {"MultiByteToWideChar", 6, h_MultiByteToWideChar},
    {"InitializeCriticalSection", 1, h_ret0}, {"EnterCriticalSection", 1, h_ret0}, {"LeaveCriticalSection", 1, h_ret0}, {"DeleteCriticalSection", 1, h_ret0},
    {"ExitProcess", 1, h_ExitProcess}, {"TerminateProcess", 2, h_ExitProcess},
    {"GetTickCount", 0, h_GetTickCount}, {"QueryPerformanceCounter", 1, h_QPC}, {"GetSystemTimeAsFileTime", 1, h_GetSystemTimeAsFileTime},
    {"GetTimeZoneInformation", 1, h_GetTimeZoneInformation}, {"GetSystemInfo", 1, h_GetSystemInfo},
    {"OutputDebugStringA", 1, h_OutputDebugStringA}, {"IsBadReadPtr", 2, h_ret0}, {"IsBadWritePtr", 2, h_ret0}, {"IsBadCodePtr", 1, h_ret0},
    {"lstrlenA", 1, h_lstrlenA}, {"lstrcpyA", 2, h_lstrcpyA}, {"lstrcmpiA", 2, h_lstrcmpiA},
    {"GetProcAddress", 2, h_GetProcAddress},
    {"CreateFileA", 7, h_CreateFileA}, {"ReadFile", 5, h_ReadFile}, {"WriteFile", 5, h_WriteFile}, {"SetFilePointer", 4, h_SetFilePointer},
    {"GetFileSize", 2, h_GetFileSize}, {"CloseHandle", 1, h_CloseHandle}, {"FlushFileBuffers", 1, h_FlushFileBuffers}, {"SetEndOfFile", 1, h_SetEndOfFile},
    {"GetDriveTypeA", 1, h_GetDriveTypeA}, {"FindFirstFileA", 2, h_FindFirstFileA}, {"Sleep", 1, h_Sleep2}, {"timeGetTime", 0, h_GetTickCount},
    {"_open", 2, h_open}, {"_creat", 2, h_creat}, {"_read", 3, h_read}, {"_write", 3, h_write}, {"_close", 1, h_close},
    {"GetActiveWindow", 0, u_GetActiveWindow}, {"GetCursorPos", 1, u_GetCursorPos}, {"ClientToScreen", 2, u_ClientToScreen}, {"OffsetRect", 3, u_OffsetRect},
    {"SetRect", 5, u_SetRect}, {"GetKeyboardState", 1, u_GetKeyboardState}, {"SetWindowLongA", 3, u_SetWindowLongA}, {"PeekMessageA", 5, u_PeekMessageA},
    {"GetMessageA", 4, u_GetMessageA}, {"DispatchMessageA", 1, u_DispatchMessageA}, {"MessageBoxA", 4, u_MessageBoxA}, {"wvsprintfA", 3, u_wvsprintfA},
    {"TranslateMessage", 1, u_one}, {"MoveWindow", 6, u_one}, {"SetWindowPos", 7, u_one}, {"KillTimer", 2, u_one}, {"DestroyWindow", 1, u_one},
    {"ShowCursor", 1, u_one}, {"GetCursor", 0, u_one}, {"SetCursor", 1, h_ret0}, {"IsIconic", 1, h_ret0}, {"GetAsyncKeyState", 1, u_GetAsyncKeyState},
    {"SetCursorPos", 2, u_one}, {"CallWindowProcA", 5, h_ret0}, {"LoadImageA", 6, h_ret0},
    {"CreateCompatibleDC", 1, gdi_CreateCompatibleDC}, {"SelectObject", 2, gdi_SelectObject}, {"GetObjectA", 3, gdi_GetObjectA}, {"StretchBlt", 11, gdi_StretchBlt}, {"BitBlt", 9, gdi_BitBlt},
    {"DeleteDC", 1, gdi_DeleteDC}, {"DeleteObject", 1, gdi_DeleteObject}, {"CreateDIBSection", 6, gdi_CreateDIBSection},
    {"GetLocalTime", 1, t_GetLocalTime},
    {"mmioOpenA", 3, w_mmioOpenA}, {"mmioClose", 2, w_mmioClose}, {"mmioGetInfo", 3, w_mmioGetInfo}, {"mmioSetInfo", 3, w_mmioSetInfo},
    {"mmioAdvance", 3, w_mmioAdvance}, {"mmioSeek", 3, w_mmioSeek}, {"mmioRead", 3, w_mmioRead}, {"mmioDescend", 4, w_mmioDescend}, {"mmioAscend", 3, w_mmioAscend},
    {"waveOutOpen", 6, w_waveOutOpen}, {"waveOutPrepareHeader", 3, w_waveOutPrepare}, {"waveOutUnprepareHeader", 3, w_waveOutUnprepare},
    {"waveOutWrite", 3, w_waveOutWrite}, {"waveOutReset", 1, h_ret0}, {"sndPlaySoundA", 2, w_sndPlaySoundA},
    {"DirectDrawCreate", 3, h_DirectDrawCreate}, {"#1", 3, h_DirectSoundCreate},
    {"CoCreateInstance", 5, h_CoCreateInstance_ds},
    {"CreateThread", 6, h_CreateThread}, {"ResumeThread", 1, h_ResumeThread}, {"SuspendThread", 1, h_SuspendThread}, {"TerminateThread", 2, h_TerminateThread}, {"ExitThread", 1, h_ExitThread},
    {"CoInitialize", 1, h_ret0}, {"CoUninitialize", 0, h_ret0},
    {0, 0, 0}
};


/* argument counts (stdcall cleanup) for imports not implemented yet; used by TMU_TRACE=1 to keep going */
static struct { const char *name; int nargs; } SN[] = {
 {"GetCursorPos",1},{"ShowCursor",1},{"GetCursor",0},{"OffsetRect",3},{"SetRect",5},{"MessageBoxA",4},{"wvsprintfA",3},{"GetAsyncKeyState",1},
 {"SetCursorPos",2},{"GetKeyboardState",1},{"GetActiveWindow",0},{"MoveWindow",6},{"SetWindowPos",7},{"KillTimer",2},{"LoadImageA",6},
 {"PeekMessageA",5},{"GetMessageA",4},{"TranslateMessage",1},{"DispatchMessageA",1},{"IsIconic",1},{"DestroyWindow",1},{"SetCursor",1},
 {"CallWindowProcA",5},{"SetWindowLongA",3},{"ClientToScreen",2},{"DeleteObject",1},{"CreateCompatibleDC",1},{"SelectObject",2},{"GetObjectA",3},
 {"StretchBlt",11},{"DeleteDC",1},{"CreateDIBSection",6},{"DirectDrawCreate",3},{"#1",3},{"waveOutUnprepareHeader",3},{"mmioClose",2},
 {"waveOutOpen",6},{"timeGetTime",0},{"mmioOpenA",3},{"mmioSeek",3},{"mmioGetInfo",3},{"mmioAdvance",3},{"mmioSetInfo",3},{"mmioDescend",4},
 {"mmioRead",3},{"mmioAscend",3},{"waveOutReset",1},{"sndPlaySoundA",2},{"waveOutPrepareHeader",3},{"waveOutWrite",3},
 {"SetEnvironmentVariableA",2},{"GetLocaleInfoA",4},{"SuspendThread",1},{"ResumeThread",1},{"CloseHandle",1},{"TerminateThread",2},
 {"ExitThread",1},{"Sleep",1},{"CreateThread",6},{"GetDriveTypeA",1},{"_write",3},{"_read",3},{"_close",1},{"_open",2},{"_creat",2},
 {"ReadFile",5},{"GetFileSize",2},{"CreateFileA",7},{"FlushFileBuffers",1},{"LoadLibraryA",1},{"SetFilePointer",4},{"WriteFile",5},
 {"SetEndOfFile",1},{"CompareStringW",6},{"CompareStringA",6},{"FileTimeToSystemTime",2},{"FileTimeToLocalFileTime",2},{"FindFirstFileA",2},
 {"RtlUnwind",4},{"GetTimeFormatA",6},{"GetDateFormatA",6},{"GetLocalTime",1},{0,0}
};
static int trace_mode = 0;

/* DOOGI.DLL replaced one character of every exported name with '_'; match with that wildcard. */
static int name_match(const char *guest, const char *real) {
    if (strcmp(guest, real) == 0) return 1;
    size_t n = strlen(guest);
    if (guest[0] == '_' && guest[1] == '_' && strcmp(guest + 1, real) == 0) return 1;
    if (n != strlen(real)) return 0;
    int mism = 0;
    for (size_t i = 0; i < n; i++) if (guest[i] != real[i]) { if (guest[i] != '_') return 0; mism++; }
    return mism <= 1;
}
static void bind_imp(Imp *im) {
    int found = 0;
    for (int i = 0; H[i].name; i++)
        if (name_match(im->name, H[i].name)) {
            if (!found) { im->fn = H[i].fn; im->nargs = H[i].nargs; im->known = 1; found = 1; }
            else fprintf(stderr, "  [import-AMBIGUOUS] %s also matches %s (nargs %d vs %d) -- first match used\n", im->name, H[i].name, H[i].nargs, im->nargs);
        }
}

static void hle_dispatch(CPU *c) {
    int idx = (int)((c->eip - STUB_BASE) / 8);
    if (dump_req) maybe_dump(c);
    ring_idx[ring_n & 63] = idx; ring_ret[ring_n & 63] = m_rd32(c, c->r[ESP]); ring_n++;
    if (idx < 0 || idx >= nimps) { fprintf(stderr, "bad stub %08x\n", c->eip); c->halted = 2; return; }
    Imp *im = &imps[idx];
    if (!im->known && trace_mode) {
        int na = -1;
        for (int i = 0; SN[i].name; i++) { const char *n = SN[i].name; if (name_match(im->name, n) || (im->name[0]=='_' && im->name[1]=='_' && !strcmp(im->name+1, n))) { na = SN[i].nargs; break; } }
        { static int tcnt[STUB_MAX]; if (tcnt[idx]++ < 5) fprintf(stderr, "[trace] %s(%08x,%08x,%08x,%08x)%s\n", im->name, ARG(0), ARG(1), ARG(2), ARG(3), na < 0 ? " ??args" : ""); }
        if (na < 0) { c->halted = 3; return; }
        uint32_t ret = m_rd32(c, c->r[ESP]); c->r[EAX] = 0; c->r[ESP] += 4 + 4 * na; c->eip = ret; return;
    }
    if (!im->known) {
        fprintf(stderr, "[UNIMPLEMENTED] %s!%s  ret=%08x args: %08x %08x %08x %08x  (instrs=%llu)\n", im->dll, im->name,
                m_rd32(c, c->r[ESP]), ARG(0), ARG(1), ARG(2), ARG(3), (unsigned long long)c->icount);
        c->halted = 3; return;
    }
    if (verbose) fprintf(stderr, "  call %s(%08x,%08x,%08x)\n", im->name, ARG(0), ARG(1), ARG(2));
    cur = im;
    { /* the engine's frame limiter spins on timeGetTime; sleep a little when it is called back-to-back */
      static int last_idx = -1, same = 0;
      if (idx == last_idx && (!strcmp(im->name + 1, "imeGetTime") || !strcmp(im->name, "timeGetTime") || !strcmp(im->name, "GetTickCount") || !strcmp(im->name + 2, "tTickCount"))) {
          if (++same >= 3 && !getenv("TMU_NOSPINSLEEP")) { struct timespec ts = { 0, 300000 }; nanosleep(&ts, NULL); }
      } else same = 0;
      last_idx = idx; }
    uint32_t r = im->fn(c);
    { static const char *lf = NULL; static int init = 0; static int cnt[STUB_MAX];
      if (!init) { lf = getenv("TMU_LOG_API"); init = 1; }
      if (lf && strstr(lf, im->name) && cnt[idx]++ < 12) fprintf(stderr, "  [api] %s(%08x,%08x,%08x) -> %08x\n", im->name, ARG(0), ARG(1), ARG(2), r); }
    if (c->halted) return;
    c->r[EAX] = r;
    uint32_t ret = m_rd32(c, c->r[ESP]);
    c->r[ESP] += 4 + 4 * im->nargs;
    c->eip = ret;
}

/* ---------- PE loading ---------- */
static uint32_t rd32f(const uint8_t *b, size_t o) { uint32_t v; memcpy(&v, b + o, 4); return v; }
static uint16_t rd16f(const uint8_t *b, size_t o) { uint16_t v; memcpy(&v, b + o, 2); return v; }

static uint32_t load_pe(const char *path, uint32_t *entry, uint32_t *export_do) {
    FILE *f = fopen(path, "rb"); if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(n); if (fread(b, 1, n, f) != (size_t)n) exit(1); fclose(f);
    uint32_t pe = rd32f(b, 0x3c);
    uint16_t nsec = rd16f(b, pe + 6), optsz = rd16f(b, pe + 20);
    uint32_t base = rd32f(b, pe + 24 + 28), size = rd32f(b, pe + 24 + 56), hdrs = rd32f(b, pe + 24 + 60);
    if (base != DLL_BASE) { fprintf(stderr, "unexpected image base %08x\n", base); exit(1); }
    *entry = base + rd32f(b, pe + 24 + 16);
    memcpy(cpu.mem + base, b, hdrs);
    size_t so = pe + 24 + optsz;
    for (int i = 0; i < nsec; i++) {
        uint32_t va = rd32f(b, so + i * 40 + 12), rs = rd32f(b, so + i * 40 + 16), ro = rd32f(b, so + i * 40 + 20);
        if (ro + rs > (uint32_t)n) rs = n - ro;
        memcpy(cpu.mem + base + va, b + ro, rs);
    }
    // imports
    uint32_t ir = rd32f(b, pe + 24 + 96 + 8);
    uint8_t *img = cpu.mem + base;
    for (uint32_t o = ir;; o += 20) {
        uint32_t ol = rd32f(img, o), nm = rd32f(img, o + 12), ft = rd32f(img, o + 16);
        if (!nm) break;
        char dll[24]; snprintf(dll, sizeof dll, "%s", (char *)img + nm);
        for (uint32_t t = ol ? ol : ft, a = ft;; t += 4, a += 4) {
            uint32_t v = rd32f(img, t); if (!v) break;
            if (nimps >= STUB_MAX) { fprintf(stderr, "too many imports\n"); exit(1); }
            Imp *im = &imps[nimps];
            snprintf(im->dll, sizeof im->dll, "%s", dll);
            if (v & 0x80000000u) snprintf(im->name, sizeof im->name, "#%u", v & 0xFFFF);
            else snprintf(im->name, sizeof im->name, "%s", (char *)img + v + 2);
            bind_imp(im);
            uint32_t stub = STUB_BASE + 8 * nimps++;
            memcpy(img + a, &stub, 4);
        }
    }
    // export
    uint32_t er = rd32f(b, pe + 24 + 96);
    if (er) {
        uint32_t nn = rd32f(img, er + 24), aof = rd32f(img, er + 28), aon = rd32f(img, er + 32), aoo = rd32f(img, er + 36);
        for (uint32_t i = 0; i < nn; i++) {
            const char *nm = (char *)img + rd32f(img, aon + 4 * i);
            if (!strcmp(nm, "_DoGameMain@16")) *export_do = base + rd32f(img, aof + 4 * rd16f(img, aoo + 2 * i));
        }
    }
    (void)size; free(b);
    return base;
}

static void call_guest(uint32_t fn, int nargs, const uint32_t *args, uint64_t budget) {
    CPU *c = &cpu;
    for (int i = nargs - 1; i >= 0; i--) { c->r[ESP] -= 4; m_wr32(c, c->r[ESP], args[i]); }
    c->r[ESP] -= 4; m_wr32(c, c->r[ESP], RET_MAGIC);
    c->eip = fn; c->halted = 0;
    cpu_run(c, budget);
}

static void dump_state(void) {
    CPU *c = &cpu;
    fprintf(stderr, "EAX=%08x ECX=%08x EDX=%08x EBX=%08x ESP=%08x EBP=%08x ESI=%08x EDI=%08x EIP=%08x FL=%03x\n",
            c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->eip, c->eflags);
}

static volatile int vm_done = 0;
static int tmu_main_impl(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <Tempest dir> [-v] [maxinstr]\n", argv[0]); return 1; }
    for (int i = 2; i < argc; i++) if (!strcmp(argv[i], "-v")) verbose = 1;
    if (getenv("TMU_BP")) { char *s = strdup(getenv("TMU_BP")), *sv = NULL; for (char *t = strtok_r(s, ",", &sv); t && cpu.ntrace < 16; t = strtok_r(NULL, ",", &sv)) cpu.trace_addr[cpu.ntrace++] = (uint32_t)strtoul(t, 0, 16); }
    cpu.prof = getenv("TMU_PROF") != NULL;
    nat_init();
    trace_mode = getenv("TMU_TRACE") != NULL; input_parse(); files_log = getenv("TMU_FILES") != NULL; if (getenv("TMU_CD")) current_cd = atoi(getenv("TMU_CD"));
    snprintf(game_root, sizeof game_root, "%s", argv[1]);
    { char sd[1000]; snprintf(sd, sizeof sd, "%s/save", game_root); mkdir(sd, 0755); }
    uint64_t budget = ~0ULL;   /* unlimited unless a limit is given on the command line */
    if (argc > 2 && argv[argc - 1][0] != '-') budget = strtoull(argv[argc - 1], 0, 10);

    cpu.mem = mmap(NULL, MEMSZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (cpu.mem == MAP_FAILED) { perror("mmap"); return 1; }
    cpu.memsz = MEMSZ; cpu.stub_lo = STUB_BASE; cpu.stub_hi = STUB_BASE + 8 * STUB_MAX; cpu.hle = hle_dispatch;
    cpu.stop_eip = RET_MAGIC; cpu.thread_ret = THREAD_RET; cpu.sched = do_sched; cpu.slice = 30000;
    thr[0].used = 1; thr[0].alive = 1; cpu.fcw = 0x37F; cpu.eflags = 2;

    // static strings
    uint32_t s = STRS_ADDR;
    cmdline_ptr = s; strcpy((char *)cpu.mem + s, "tempest.exe"); s += 32;
    exe_name_ptr = s; strcpy((char *)cpu.mem + s, "C:\\Tempest\\tempest.exe"); s += 64;
    env_a_ptr = s; memcpy(cpu.mem + s, "TEMP=C:\\TEMP\0\0", 14); s += 32;
    env_w_ptr = s; { const char *e = "TEMP=C:\\TEMP"; for (int i = 0; e[i]; i++) m_wr16(&cpu, s + 2 * i, e[i]); } s += 64;

    // TEB / PEB / stack
    m_wr32(&cpu, TEB_ADDR + 0x00, 0xFFFFFFFFu);
    m_wr32(&cpu, TEB_ADDR + 0x04, STACK_TOP); m_wr32(&cpu, TEB_ADDR + 0x08, STACK_TOP - STACK_SIZE);
    m_wr32(&cpu, TEB_ADDR + 0x18, TEB_ADDR); m_wr32(&cpu, TEB_ADDR + 0x20, 1234); m_wr32(&cpu, TEB_ADDR + 0x24, 1);
    m_wr32(&cpu, TEB_ADDR + 0x2C, TEB_ADDR + 0x700); m_wr32(&cpu, TEB_ADDR + 0x30, PEB_ADDR);
    m_wr32(&cpu, PEB_ADDR + 8, 0x00400000);
    cpu.fs_base = TEB_ADDR; cpu.r[ESP] = STACK_TOP - 16;

    char path[1024]; snprintf(path, sizeof path, "%s/dllmain.dll", argv[1]);
    uint32_t entry = 0, do_main = 0;
    uint32_t base = load_pe(path, &entry, &do_main);
    fprintf(stderr, "loaded dllmain.dll base=%08x entry=%08x _DoGameMain=%08x imports=%d\n", base, entry, do_main, nimps);
    int unk = 0; for (int i = 0; i < nimps; i++) if (!imps[i].known) unk++;
    fprintf(stderr, "imports unimplemented so far: %d / %d\n", unk, nimps);
    for (int i = 0; i < nimps; i++) if (!imps[i].known) fprintf(stderr, "  unimplemented: %s!%s\n", imps[i].dll, imps[i].name);
    for (int i = 0; i < nimps; i++) fprintf(stderr, "  [import %3d] stub=%08x %s!%s nargs=%d %s\n", i, STUB_BASE + 8 * i, imps[i].dll, imps[i].name, imps[i].nargs, imps[i].known ? "" : "UNIMPL");

    uint32_t a1[3] = {base, 1, 0};
    call_guest(entry, 3, a1, budget);
    fprintf(stderr, "DllMain(ATTACH): halted=%d eax=%u instrs=%llu\n", cpu.halted, cpu.r[EAX], (unsigned long long)cpu.icount);
    if (cpu.halted != 1) { dump_state(); return 3; }

    uint32_t test_ptr = STRS_ADDR + 0x800; memcpy(cpu.mem + test_ptr, "test\0", 5);
    uint32_t a2[4] = {0x00050001, 1, 6, test_ptr};   /* what tempest.exe passes: hwnd, 1, 6, "test" */
    call_guest(do_main, 4, a2, budget);
    wave_dump_close(); nat_report(); if (cpu.prof) cpu_prof_dump();
    fprintf(stderr, "_DoGameMain: halted=%d eax=%u instrs=%llu\n", cpu.halted, cpu.r[EAX], (unsigned long long)cpu.icount);
    if (cpu.halted != 1) dump_state();
    return 0;
}

int tmu_main(int argc, char **argv) { int rc = tmu_main_impl(argc, argv); vm_done = 1; return rc; }

/* ---- API for platform shells ---- */
const uint32_t *tmu_framebuffer(int *seq) { *seq = tmu_fb_seq; return tmu_fb; }
void tmu_input_mouse(int x, int y, int down) { mouse_x = x; mouse_y = y; keys[1] = down ? 1 : 0; }
void tmu_input_key(int vk, int down) { keys[vk & 255] = down ? 1 : 0; }
void tmu_input_key_tap(int vk, int polls) { keys[vk & 255] = 1; tap[vk & 255] = polls ? polls : 6; }
void tmu_status(int *frame, int *halted, unsigned long long *icount, unsigned *eip) { *frame = frame_no; *halted = vm_done ? 3 : cpu.halted; *icount = cpu.icount; *eip = cpu.eip; }
void tmu_request_dump(void) { dump_req = 1; }
void tmu_set_cd(int n) { if (n >= 1 && n <= 4) current_cd = n; }
int  tmu_get_cd(void) { return current_cd; }
void tmu_set_speed(int n) { if (n < 1) n = 1; if (n > 8) n = 8; g_speed_req = n; }
int  tmu_get_speed(void) { return g_speed_req; }
#ifndef TMU_LIB
int main(int argc, char **argv) { return tmu_main(argc, argv); }
#endif
