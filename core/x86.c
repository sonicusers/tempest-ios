#include "x86.h"
#include <stdio.h>
#include <math.h>
#include <setjmp.h>

#define CF 0x001
#define PF 0x004
#define AF 0x010
#define ZF 0x040
#define SF 0x080
#define DF 0x400
#define OF 0x800

#define MASK(sz) ((sz) == 4 ? 0xFFFFFFFFu : (sz) == 2 ? 0xFFFFu : 0xFFu)
#define SIGN(sz) ((sz) == 4 ? 0x80000000u : (sz) == 2 ? 0x8000u : 0x80u)

static jmp_buf jb;

/* ---- fault diagnostics: ring of recent control transfers (kind 1=ret 2=call 3=call[ind] 4=jmp[ind] 5=leave) ---- */
typedef struct { uint8_t kind; uint32_t from, to, esp; } XferRec;
static XferRec xf_ring[128]; static unsigned xf_n = 0;
#define XF(k, f, t, sp) do { XferRec *_x = &xf_ring[xf_n++ & 127]; _x->kind = (k); _x->from = (f); _x->to = (t); _x->esp = (sp); } while (0)
static void fault_context(CPU *c) {
    fprintf(stderr, "[FAULT-CTX] EAX=%08x ECX=%08x EDX=%08x EBX=%08x ESP=%08x EBP=%08x ESI=%08x EDI=%08x FL=%03x\n",
            c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->eflags);
    fprintf(stderr, "[FAULT-CTX] memsz=%08x  stack@ESP:", c->memsz);
    for (int i = 0; i < 8; i++) fprintf(stderr, " %08x", m_rd32(c, c->r[ESP] + 4 * i));
    fprintf(stderr, "\n[FAULT-CTX] stack@EBP:");
    for (int i = 0; i < 8; i++) fprintf(stderr, " %08x", m_rd32(c, c->r[EBP] + 4 * i));
    fprintf(stderr, "\n[FAULT-CTX] last control transfers (oldest first; 1=ret 2=call 3=call[ind] 4=jmp[ind] 5=leave):\n");
    for (int i = 64; i >= 1; i--) {
        if (xf_n < (unsigned)i) continue;
        XferRec *x = &xf_ring[(xf_n - i) & 127];
        fprintf(stderr, "  k%d %08x -> %08x  esp=%08x\n", x->kind, x->from, x->to, x->esp);
    }
    fflush(stderr);
}

static void fault(CPU *c, uint32_t a, const char *what) {
    fprintf(stderr, "[FAULT] %s addr=%08x eip=%08x (opcode bytes:", what, a, c->eip0);
    for (int i = 0; i < 8; i++) fprintf(stderr, " %02x", m_rd8(c, c->eip0 + i));
    fprintf(stderr, ")\n");
    fault_context(c);
    c->halted = 2; c->fault_addr = a;
    longjmp(jb, 1);
}

static inline uint8_t rd8(CPU *c, uint32_t a)  { if (a >= c->memsz) fault(c, a, "read8");  return c->mem[a]; }
static inline uint16_t rd16(CPU *c, uint32_t a){ if (a + 1 >= c->memsz) fault(c, a, "read16"); uint16_t v; memcpy(&v, c->mem + a, 2); return v; }
static inline uint32_t rd32(CPU *c, uint32_t a){ if (a + 3 >= c->memsz) fault(c, a, "read32"); uint32_t v; memcpy(&v, c->mem + a, 4); return v; }
static inline void wr8(CPU *c, uint32_t a, uint8_t v)   { if (a >= c->memsz) fault(c, a, "write8");  c->mem[a] = v; }
static inline void wr16(CPU *c, uint32_t a, uint16_t v) { if (a + 1 >= c->memsz) fault(c, a, "write16"); memcpy(c->mem + a, &v, 2); }
static inline void wr32(CPU *c, uint32_t a, uint32_t v) { if (a + 3 >= c->memsz) fault(c, a, "write32"); memcpy(c->mem + a, &v, 4); }
static inline uint32_t rdsz(CPU *c, uint32_t a, int sz) { return sz == 4 ? rd32(c, a) : sz == 2 ? rd16(c, a) : rd8(c, a); }
static inline void wrsz(CPU *c, uint32_t a, uint32_t v, int sz) { if (sz == 4) wr32(c, a, v); else if (sz == 2) wr16(c, a, (uint16_t)v); else wr8(c, a, (uint8_t)v); }

static inline uint8_t f8(CPU *c)   { return rd8(c, c->eip++); }
static inline uint16_t f16(CPU *c) { uint16_t v = rd16(c, c->eip); c->eip += 2; return v; }
static inline uint32_t f32(CPU *c) { uint32_t v = rd32(c, c->eip); c->eip += 4; return v; }

static inline void push32(CPU *c, uint32_t v) { c->r[ESP] -= 4; wr32(c, c->r[ESP], v); }
static inline uint32_t pop32(CPU *c) { uint32_t v = rd32(c, c->r[ESP]); c->r[ESP] += 4; return v; }

static inline uint32_t get_reg(CPU *c, int r, int sz) {
    if (sz == 4) return c->r[r];
    if (sz == 2) return c->r[r] & 0xFFFF;
    return r < 4 ? (c->r[r] & 0xFF) : ((c->r[r - 4] >> 8) & 0xFF);
}
static inline void set_reg(CPU *c, int r, uint32_t v, int sz) {
    if (sz == 4) c->r[r] = v;
    else if (sz == 2) c->r[r] = (c->r[r] & 0xFFFF0000u) | (v & 0xFFFF);
    else if (r < 4) c->r[r] = (c->r[r] & 0xFFFFFF00u) | (v & 0xFF);
    else c->r[r - 4] = (c->r[r - 4] & 0xFFFF00FFu) | ((v & 0xFF) << 8);
}

typedef struct { int mod, reg, rm; uint32_t ea; } MR;

static void modrm(CPU *c, MR *m, uint32_t segb) {
    uint8_t b = f8(c);
    m->mod = b >> 6; m->reg = (b >> 3) & 7; m->rm = b & 7; m->ea = 0;
    if (m->mod == 3) return;
    uint32_t ea = 0;
    if (m->rm == 4) {
        uint8_t s = f8(c);
        int sc = s >> 6, idx = (s >> 3) & 7, base = s & 7;
        if (base == 5 && m->mod == 0) ea = f32(c); else ea = c->r[base];
        if (idx != 4) ea += c->r[idx] << sc;
    } else if (m->rm == 5 && m->mod == 0) {
        ea = f32(c);
    } else ea = c->r[m->rm];
    if (m->mod == 1) ea += (int32_t)(int8_t)f8(c);
    else if (m->mod == 2) ea += f32(c);
    m->ea = ea + segb;
}
static inline uint32_t get_rm(CPU *c, MR *m, int sz) { return m->mod == 3 ? get_reg(c, m->rm, sz) : rdsz(c, m->ea, sz); }
static inline void set_rm(CPU *c, MR *m, uint32_t v, int sz) { if (m->mod == 3) set_reg(c, m->rm, v, sz); else wrsz(c, m->ea, v, sz); }

static inline void setf(CPU *c, uint32_t m, int v) { if (v) c->eflags |= m; else c->eflags &= ~m; }
static inline void szp(CPU *c, uint32_t r, int sz) {
    r &= MASK(sz);
    setf(c, ZF, r == 0);
    setf(c, SF, (r >> (8 * sz - 1)) & 1);
    setf(c, PF, !__builtin_parity(r & 0xFF));
}

static uint32_t alu(CPU *c, int op, uint32_t a, uint32_t b, int sz) {
    uint32_t mask = MASK(sz), sg = SIGN(sz);
    a &= mask; b &= mask;
    uint64_t t; uint32_t r; uint32_t cin = c->eflags & CF;
    switch (op) {
    case 0: t = (uint64_t)a + b; goto addc;
    case 2: t = (uint64_t)a + b + cin;
    addc:
        r = (uint32_t)t & mask;
        setf(c, CF, (t >> (8 * sz)) & 1);
        setf(c, OF, ((a ^ r) & (b ^ r) & sg) != 0);
        setf(c, AF, ((a ^ b ^ r) & 0x10) != 0);
        break;
    case 5: case 7: case 3: {
        uint64_t sub = (uint64_t)b + (op == 3 ? cin : 0);
        r = (uint32_t)((uint64_t)a - sub) & mask;
        setf(c, CF, (uint64_t)a < sub);
        setf(c, OF, ((a ^ b) & (a ^ r) & sg) != 0);
        setf(c, AF, ((a ^ b ^ r) & 0x10) != 0);
        break; }
    case 1: r = a | b; goto logic;
    case 4: r = a & b; goto logic;
    default: r = a ^ b;
    logic:
        setf(c, CF, 0); setf(c, OF, 0); setf(c, AF, 0);
        break;
    }
    szp(c, r, sz);
    return r;
}

static int cc(CPU *c, int n) {
    uint32_t f = c->eflags; int r;
    switch (n >> 1) {
    case 0: r = (f & OF) != 0; break;
    case 1: r = (f & CF) != 0; break;
    case 2: r = (f & ZF) != 0; break;
    case 3: r = (f & (CF | ZF)) != 0; break;
    case 4: r = (f & SF) != 0; break;
    case 5: r = (f & PF) != 0; break;
    case 6: r = ((f & SF) != 0) != ((f & OF) != 0); break;
    default: r = (f & ZF) || (((f & SF) != 0) != ((f & OF) != 0)); break;
    }
    return (n & 1) ? !r : r;
}

static uint32_t shift(CPU *c, int op, uint32_t v, int cnt, int sz) {
    uint32_t mask = MASK(sz); int bits = 8 * sz; cnt &= 31;
    if (!cnt) return v;
    v &= mask;
    uint32_t r; int cf;
    switch (op) {
    case 0: { int n = cnt % bits; r = n ? ((v << n) | (v >> (bits - n))) & mask : v;
        setf(c, CF, r & 1); setf(c, OF, ((r >> (bits - 1)) & 1) ^ (r & 1)); return r; }
    case 1: { int n = cnt % bits; r = n ? ((v >> n) | (v << (bits - n))) & mask : v;
        setf(c, CF, (r >> (bits - 1)) & 1); setf(c, OF, ((r >> (bits - 1)) ^ (r >> (bits - 2))) & 1); return r; }
    case 2: for (int i = 0; i < cnt; i++) { int nc = (v >> (bits - 1)) & 1; v = ((v << 1) | (c->eflags & CF)) & mask; setf(c, CF, nc); }
        setf(c, OF, ((v >> (bits - 1)) & 1) ^ (c->eflags & CF)); return v;
    case 3: for (int i = 0; i < cnt; i++) { int nc = v & 1; v = (v >> 1) | ((c->eflags & CF) ? (1u << (bits - 1)) : 0); setf(c, CF, nc); }
        setf(c, OF, ((v >> (bits - 1)) ^ (v >> (bits - 2))) & 1); return v;
    case 4: case 6: { uint64_t t = (uint64_t)v << cnt; cf = cnt <= bits ? (int)((t >> bits) & 1) : 0; r = (uint32_t)t & mask;
        setf(c, CF, cf); setf(c, OF, ((r >> (bits - 1)) & 1) ^ cf); szp(c, r, sz); return r; }
    case 5: { cf = cnt <= bits ? (int)((v >> (cnt - 1)) & 1) : 0; r = cnt >= bits ? 0 : v >> cnt;
        setf(c, CF, cf); setf(c, OF, (v >> (bits - 1)) & 1); szp(c, r, sz); return r; }
    default: { int32_t s = sz == 4 ? (int32_t)v : sz == 2 ? (int16_t)v : (int8_t)v;
        r = (uint32_t)(s >> cnt) & mask; cf = (s >> (cnt - 1)) & 1;
        setf(c, CF, cf); setf(c, OF, 0); szp(c, r, sz); return r; }
    }
}

static void group3(CPU *c, MR *m, int sz) {
    uint32_t v = get_rm(c, m, sz), mask = MASK(sz);
    switch (m->reg) {
    case 0: case 1: { uint32_t imm = sz == 4 ? f32(c) : sz == 2 ? f16(c) : f8(c); alu(c, 4, v, imm, sz); break; }
    case 2: set_rm(c, m, ~v & mask, sz); break;
    case 3: { uint32_t r = alu(c, 5, 0, v, sz); set_rm(c, m, r, sz); setf(c, CF, (v & mask) != 0); break; }
    case 4:
        if (sz == 1) { uint32_t r = (c->r[EAX] & 0xFF) * v; set_reg(c, EAX, r, 2); setf(c, CF, (r >> 8) != 0); setf(c, OF, (r >> 8) != 0); }
        else if (sz == 2) { uint32_t r = (c->r[EAX] & 0xFFFF) * v; set_reg(c, EAX, r, 2); set_reg(c, EDX, r >> 16, 2); setf(c, CF, (r >> 16) != 0); setf(c, OF, (r >> 16) != 0); }
        else { uint64_t r = (uint64_t)c->r[EAX] * v; c->r[EAX] = (uint32_t)r; c->r[EDX] = (uint32_t)(r >> 32); setf(c, CF, (r >> 32) != 0); setf(c, OF, (r >> 32) != 0); }
        break;
    case 5:
        if (sz == 1) { int32_t r = (int8_t)c->r[EAX] * (int8_t)v; set_reg(c, EAX, (uint32_t)r, 2); setf(c, CF, r != (int8_t)r); setf(c, OF, r != (int8_t)r); }
        else if (sz == 2) { int32_t r = (int16_t)c->r[EAX] * (int16_t)v; set_reg(c, EAX, (uint32_t)r, 2); set_reg(c, EDX, (uint32_t)r >> 16, 2); setf(c, CF, r != (int16_t)r); setf(c, OF, r != (int16_t)r); }
        else { int64_t r = (int64_t)(int32_t)c->r[EAX] * (int32_t)v; c->r[EAX] = (uint32_t)r; c->r[EDX] = (uint32_t)((uint64_t)r >> 32); setf(c, CF, r != (int32_t)r); setf(c, OF, r != (int32_t)r); }
        break;
    case 6:
        if (v == 0) fault(c, 0, "divide by zero");
        if (sz == 1) { uint32_t n = c->r[EAX] & 0xFFFF; uint32_t q = n / v, rm = n % v; if (q > 0xFF) fault(c, 0, "div overflow"); set_reg(c, EAX, q | (rm << 8), 2); }
        else if (sz == 2) { uint32_t n = (c->r[EDX] << 16) | (c->r[EAX] & 0xFFFF); uint32_t q = n / v, rm = n % v; if (q > 0xFFFF) fault(c, 0, "div overflow"); set_reg(c, EAX, q, 2); set_reg(c, EDX, rm, 2); }
        else { uint64_t n = ((uint64_t)c->r[EDX] << 32) | c->r[EAX]; uint64_t q = n / v; if (q > 0xFFFFFFFFull) fault(c, 0, "div overflow"); c->r[EAX] = (uint32_t)q; c->r[EDX] = (uint32_t)(n % v); }
        break;
    default:
        if (v == 0) fault(c, 0, "divide by zero");
        if (sz == 1) { int32_t n = (int16_t)c->r[EAX], d = (int8_t)v; int32_t q = n / d, rm = n % d; if (q != (int8_t)q) fault(c, 0, "idiv overflow"); set_reg(c, EAX, (uint32_t)(q & 0xFF) | ((uint32_t)(rm & 0xFF) << 8), 2); }
        else if (sz == 2) { int32_t n = (int32_t)((c->r[EDX] << 16) | (c->r[EAX] & 0xFFFF)), d = (int16_t)v; int32_t q = n / d, rm = n % d; if (q != (int16_t)q) fault(c, 0, "idiv overflow"); set_reg(c, EAX, (uint32_t)q, 2); set_reg(c, EDX, (uint32_t)rm, 2); }
        else { int64_t n = (int64_t)(((uint64_t)c->r[EDX] << 32) | c->r[EAX]); int64_t d = (int32_t)v; if (d == -1 && n == INT64_MIN) fault(c, 0, "idiv overflow"); int64_t q = n / d; if (q != (int32_t)q) fault(c, 0, "idiv overflow"); c->r[EAX] = (uint32_t)q; c->r[EDX] = (uint32_t)(n % d); }
        break;
    }
}

/* ---------------- x87 ---------------- */
#define ST(i) c->st[(c->top + (i)) & 7]
static void fpush(CPU *c, double v) { c->top = (c->top - 1) & 7; c->st[c->top] = v; }
static double fpop(CPU *c) { double v = c->st[c->top]; c->top = (c->top + 1) & 7; return v; }
static double farith(int op, double a, double b) {
    switch (op) { case 0: return a + b; case 1: return a * b; case 4: return a - b; case 5: return b - a; case 6: return a / b; default: return b / a; }
}
static void fcmp(CPU *c, double a, double b) {
    c->fsw &= ~0x4500;
    if (isnan(a) || isnan(b)) c->fsw |= 0x4500;
    else if (a < b) c->fsw |= 0x0100;
    else if (a == b) c->fsw |= 0x4000;
}
static void fcomi(CPU *c, double a, double b) {
    setf(c, OF | SF | AF, 0);
    if (isnan(a) || isnan(b)) { setf(c, ZF, 1); setf(c, PF, 1); setf(c, CF, 1); }
    else { setf(c, ZF, a == b); setf(c, PF, 0); setf(c, CF, a < b); }
}
static int64_t fround(CPU *c, double v, int bits) {
    double r;
    switch ((c->fcw >> 10) & 3) { case 0: r = nearbyint(v); break; case 1: r = floor(v); break; case 2: r = ceil(v); break; default: r = trunc(v); break; }
    if (isnan(r)) return bits == 16 ? (int64_t)0x8000 : bits == 32 ? (int64_t)0x80000000u : (int64_t)0x8000000000000000ull;
    double lim = bits == 16 ? 32768.0 : bits == 32 ? 2147483648.0 : 9223372036854775808.0;
    if (r >= lim || r < -lim) return bits == 16 ? (int64_t)0x8000 : bits == 32 ? (int64_t)0x80000000u : (int64_t)0x8000000000000000ull;
    return (int64_t)r;
}
static double ld80(CPU *c, uint32_t a) {
    uint64_t man = (uint64_t)rd32(c, a) | ((uint64_t)rd32(c, a + 4) << 32); uint16_t se = rd16(c, a + 8);
    int e = se & 0x7FFF; int s = se >> 15;
    double v;
    if (e == 0 && man == 0) v = 0; else if (e == 0x7FFF) v = (man << 1) ? NAN : INFINITY; else v = ldexp((double)man, e - 16383 - 63);
    return s ? -v : v;
}
static void st80(CPU *c, uint32_t a, double v) {
    uint64_t man; int e; int s = signbit(v) ? 1 : 0; v = fabs(v);
    if (v == 0) { man = 0; e = 0; }
    else if (isinf(v)) { man = 0x8000000000000000ull; e = 0x7FFF; }
    else if (isnan(v)) { man = 0xC000000000000000ull; e = 0x7FFF; }
    else { int ex; double f = frexp(v, &ex); man = (uint64_t)ldexp(f, 64); e = ex - 1 + 16383; }
    wr32(c, a, (uint32_t)man); wr32(c, a + 4, (uint32_t)(man >> 32)); wr16(c, a + 8, (uint16_t)((s << 15) | e));
}
static uint16_t get_fsw(CPU *c) { return (c->fsw & ~0x3800) | (c->top << 11); }

static void fpu(CPU *c, int op, uint32_t segb) {
    MR m; modrm(c, &m, segb);
    int r = m.reg;
    int mem = m.mod != 3, i = m.rm;
    switch (op) {
    case 0xD8: {
        double b = mem ? (double)(union { uint32_t u; float f; }){ .u = rd32(c, m.ea) }.f : ST(i);
        if (r == 2) fcmp(c, ST(0), b); else if (r == 3) { fcmp(c, ST(0), b); fpop(c); }
        else ST(0) = farith(r, ST(0), b);
        break; }
    case 0xDC:
        if (mem) {
            union { uint64_t u; double d; } x; x.u = (uint64_t)rd32(c, m.ea) | ((uint64_t)rd32(c, m.ea + 4) << 32);
            if (r == 2) fcmp(c, ST(0), x.d); else if (r == 3) { fcmp(c, ST(0), x.d); fpop(c); } else ST(0) = farith(r, ST(0), x.d);
        } else { int o = r; if (o >= 4) o ^= 1; if (r == 2 || r == 3) fcmp(c, ST(0), ST(i)); else ST(i) = farith(o, ST(i), ST(0)); }
        break;
    case 0xDA:
        if (mem) { double b = (int32_t)rd32(c, m.ea); if (r == 2) fcmp(c, ST(0), b); else if (r == 3) { fcmp(c, ST(0), b); fpop(c); } else ST(0) = farith(r, ST(0), b); }
        else if (r == 5 && i == 1) { fcmp(c, ST(0), ST(1)); fpop(c); fpop(c); }
        else if (r < 4) { int cnd = r == 0 ? (c->eflags & CF) : r == 1 ? (c->eflags & ZF) : r == 2 ? (c->eflags & (CF | ZF)) : (c->eflags & PF); if (cnd) ST(0) = ST(i); }
        else fault(c, 0, "unsupported DA");
        break;
    case 0xDE:
        if (mem) { double b = (int16_t)rd16(c, m.ea); if (r == 2) fcmp(c, ST(0), b); else if (r == 3) { fcmp(c, ST(0), b); fpop(c); } else ST(0) = farith(r, ST(0), b); }
        else if (r == 3 && i == 1) { fcmp(c, ST(0), ST(1)); fpop(c); fpop(c); }
        else { int o = r; if (o >= 4) o ^= 1; ST(i) = farith(o, ST(i), ST(0)); fpop(c); }
        break;
    case 0xD9:
        if (mem) {
            switch (r) {
            case 0: { union { uint32_t u; float f; } x; x.u = rd32(c, m.ea); fpush(c, x.f); break; }
            case 2: case 3: { union { uint32_t u; float f; } x; x.f = (float)ST(0); wr32(c, m.ea, x.u); if (r == 3) fpop(c); break; }
            case 5: c->fcw = rd16(c, m.ea); break;
            case 7: wr16(c, m.ea, c->fcw); break;
            case 4: break;
            case 6: wr16(c, m.ea, c->fcw); wr16(c, m.ea + 4, get_fsw(c)); break;
            default: fault(c, 0, "unsupported D9 mem");
            }
        } else {
            int sub = (r << 3) | i;
            if (r == 0) fpush(c, ST(i));
            else if (r == 1) { double t = ST(0); ST(0) = ST(i); ST(i) = t; }
            else switch (0xC0 | sub) {
            case 0xD0: break;
            case 0xE0: ST(0) = -ST(0); break;
            case 0xE1: ST(0) = fabs(ST(0)); break;
            case 0xE4: fcmp(c, ST(0), 0.0); break;
            case 0xE5: { double v = ST(0); c->fsw &= ~0x4700; if (isnan(v)) c->fsw |= 0x100; else if (isinf(v)) c->fsw |= 0x500; else if (v == 0) c->fsw |= 0x4000; else c->fsw |= 0x400; if (signbit(v)) c->fsw |= 0x200; break; }
            case 0xE8: fpush(c, 1.0); break;
            case 0xE9: fpush(c, 3.321928094887362); break;
            case 0xEA: fpush(c, 1.4426950408889634); break;
            case 0xEB: fpush(c, 3.141592653589793); break;
            case 0xEC: fpush(c, 0.3010299956639812); break;
            case 0xED: fpush(c, 0.6931471805599453); break;
            case 0xEE: fpush(c, 0.0); break;
            case 0xF0: ST(0) = pow(2.0, ST(0)) - 1.0; break;
            case 0xF1: { double x = ST(0), y = ST(1); fpop(c); ST(0) = y * log2(x); break; }
            case 0xF2: ST(0) = tan(ST(0)); fpush(c, 1.0); c->fsw &= ~0x400; break;
            case 0xF3: { double x = ST(0), y = ST(1); fpop(c); ST(0) = atan2(y, x); break; }
            case 0xF4: { int ex; double f = frexp(ST(0), &ex); ST(0) = ex - 1; fpush(c, f * 2); break; }
            case 0xF5: case 0xF8: { double a = ST(0), b = ST(1); ST(0) = fmod(a, b); c->fsw &= ~0x400; break; }
            case 0xF6: c->top = (c->top - 1) & 7; break;
            case 0xF7: c->top = (c->top + 1) & 7; break;
            case 0xF9: { double x = ST(0), y = ST(1); fpop(c); ST(0) = y * log2(x + 1.0); break; }
            case 0xFA: ST(0) = sqrt(ST(0)); break;
            case 0xFB: { double x = ST(0); ST(0) = sin(x); fpush(c, cos(x)); c->fsw &= ~0x400; break; }
            case 0xFC: switch ((c->fcw >> 10) & 3) { case 0: ST(0) = nearbyint(ST(0)); break; case 1: ST(0) = floor(ST(0)); break; case 2: ST(0) = ceil(ST(0)); break; default: ST(0) = trunc(ST(0)); } break;
            case 0xFD: ST(0) = ldexp(ST(0), (int)trunc(ST(1))); break;
            case 0xFE: ST(0) = sin(ST(0)); c->fsw &= ~0x400; break;
            case 0xFF: ST(0) = cos(ST(0)); c->fsw &= ~0x400; break;
            default: fault(c, 0, "unsupported D9 reg");
            }
        }
        break;
    case 0xDB:
        if (mem) {
            switch (r) {
            case 0: fpush(c, (int32_t)rd32(c, m.ea)); break;
            case 1: wr32(c, m.ea, (uint32_t)(int32_t)trunc(ST(0))); fpop(c); break;
            case 2: wr32(c, m.ea, (uint32_t)fround(c, ST(0), 32)); break;
            case 3: wr32(c, m.ea, (uint32_t)fround(c, ST(0), 32)); fpop(c); break;
            case 5: fpush(c, ld80(c, m.ea)); break;
            case 7: st80(c, m.ea, ST(0)); fpop(c); break;
            default: fault(c, 0, "unsupported DB mem");
            }
        } else if (r == 5) fcomi(c, ST(0), ST(i));
        else if (r == 6) fcomi(c, ST(0), ST(i));
        else if (r == 4 && i == 2) c->fsw &= 0x7F00;
        else if (r == 4 && i == 3) { c->fcw = 0x37F; c->fsw = 0; c->top = 0; }
        else if (r < 4) { int cnd = r == 0 ? !(c->eflags & CF) : r == 1 ? !(c->eflags & ZF) : r == 2 ? !(c->eflags & (CF | ZF)) : !(c->eflags & PF); if (cnd) ST(0) = ST(i); }
        else fault(c, 0, "unsupported DB reg");
        break;
    case 0xDD:
        if (mem) {
            switch (r) {
            case 0: { union { uint64_t u; double d; } x; x.u = (uint64_t)rd32(c, m.ea) | ((uint64_t)rd32(c, m.ea + 4) << 32); fpush(c, x.d); break; }
            case 1: { union { uint64_t u; double d; } x; x.d = trunc(ST(0)); fpop(c); (void)x; break; }
            case 2: case 3: { union { uint64_t u; double d; } x; x.d = ST(0); wr32(c, m.ea, (uint32_t)x.u); wr32(c, m.ea + 4, (uint32_t)(x.u >> 32)); if (r == 3) fpop(c); break; }
            case 7: wr16(c, m.ea, get_fsw(c)); break;
            default: fault(c, 0, "unsupported DD mem");
            }
        } else switch (r) {
            case 0: break;
            case 2: ST(i) = ST(0); break;
            case 3: ST(i) = ST(0); fpop(c); break;
            case 4: fcmp(c, ST(0), ST(i)); break;
            case 5: fcmp(c, ST(0), ST(i)); fpop(c); break;
            default: fault(c, 0, "unsupported DD reg");
        }
        break;
    case 0xDF:
        if (mem) {
            switch (r) {
            case 0: fpush(c, (int16_t)rd16(c, m.ea)); break;
            case 1: wr16(c, m.ea, (uint16_t)(int16_t)trunc(ST(0))); fpop(c); break;
            case 2: wr16(c, m.ea, (uint16_t)fround(c, ST(0), 16)); break;
            case 3: wr16(c, m.ea, (uint16_t)fround(c, ST(0), 16)); fpop(c); break;
            case 5: { uint64_t u = (uint64_t)rd32(c, m.ea) | ((uint64_t)rd32(c, m.ea + 4) << 32); fpush(c, (double)(int64_t)u); break; }
            case 7: { uint64_t u = (uint64_t)fround(c, ST(0), 64); wr32(c, m.ea, (uint32_t)u); wr32(c, m.ea + 4, (uint32_t)(u >> 32)); fpop(c); break; }
            default: fault(c, 0, "unsupported DF mem");
            }
        } else if (r == 4 && i == 0) set_reg(c, EAX, get_fsw(c), 2);
        else if (r == 5) { fcomi(c, ST(0), ST(i)); fpop(c); }
        else if (r == 6) { fcomi(c, ST(0), ST(i)); fpop(c); }
        else fault(c, 0, "unsupported DF reg");
        break;
    }
}

/* ---------------- main decoder ---------------- */
static void step(CPU *c) {
    c->eip0 = c->eip;
    int osz = 4, rep = 0; uint32_t segb = 0; uint8_t op; MR m;
    for (;;) {
        op = f8(c);
        if (op == 0x66) osz = 2;
        else if (op == 0xF3) rep = 1;
        else if (op == 0xF2) rep = 2;
        else if (op == 0x64) segb = c->fs_base;
        else if (op == 0x65 || op == 0x26 || op == 0x2E || op == 0x36 || op == 0x3E || op == 0xF0) ;
        else break;
    }
    c->icount++;

    if (op < 0x40 && (op & 7) < 6) {
        int a = op >> 3, form = op & 7, sz = (form & 1) ? osz : 1; uint32_t x, y, r;
        switch (form >> 1) {
        case 0: modrm(c, &m, segb); x = get_rm(c, &m, sz); y = get_reg(c, m.reg, sz); r = alu(c, a, x, y, sz); if (a != 7) set_rm(c, &m, r, sz); break;
        case 1: modrm(c, &m, segb); x = get_reg(c, m.reg, sz); y = get_rm(c, &m, sz); r = alu(c, a, x, y, sz); if (a != 7) set_reg(c, m.reg, r, sz); break;
        default: y = sz == 4 ? f32(c) : sz == 2 ? f16(c) : f8(c); x = get_reg(c, EAX, sz); r = alu(c, a, x, y, sz); if (a != 7) set_reg(c, EAX, r, sz); break;
        }
        return;
    }
    switch (op) {
    case 0x0F: goto twobyte;
    case 0x40 ... 0x47: { int r = op & 7; uint32_t v = get_reg(c, r, osz), nv = (v + 1) & MASK(osz); uint32_t cf = c->eflags & CF; alu(c, 0, v, 1, osz); c->eflags = (c->eflags & ~CF) | cf; set_reg(c, r, nv, osz); return; }
    case 0x48 ... 0x4F: { int r = op & 7; uint32_t v = get_reg(c, r, osz), nv = (v - 1) & MASK(osz); uint32_t cf = c->eflags & CF; alu(c, 5, v, 1, osz); c->eflags = (c->eflags & ~CF) | cf; set_reg(c, r, nv, osz); return; }
    case 0x50 ... 0x57: { uint32_t v = c->r[op & 7]; push32(c, v); return; }
    case 0x58 ... 0x5F: { uint32_t v = pop32(c); c->r[op & 7] = v; return; }
    case 0x60: { uint32_t sp = c->r[ESP]; push32(c, c->r[EAX]); push32(c, c->r[ECX]); push32(c, c->r[EDX]); push32(c, c->r[EBX]); push32(c, sp); push32(c, c->r[EBP]); push32(c, c->r[ESI]); push32(c, c->r[EDI]); return; }
    case 0x61: { c->r[EDI] = pop32(c); c->r[ESI] = pop32(c); c->r[EBP] = pop32(c); pop32(c); c->r[EBX] = pop32(c); c->r[EDX] = pop32(c); c->r[ECX] = pop32(c); c->r[EAX] = pop32(c); return; }
    case 0x68: push32(c, f32(c)); return;
    case 0x6A: push32(c, (uint32_t)(int32_t)(int8_t)f8(c)); return;
    case 0x69: case 0x6B: {
        modrm(c, &m, segb); int32_t y = (int32_t)get_rm(c, &m, osz);
        int32_t imm = op == 0x69 ? (osz == 4 ? (int32_t)f32(c) : (int16_t)f16(c)) : (int8_t)f8(c);
        if (osz == 2) y = (int16_t)y;
        int64_t r = (int64_t)y * imm; set_reg(c, m.reg, (uint32_t)r, osz);
        int ov = osz == 4 ? r != (int32_t)r : r != (int16_t)r; setf(c, CF, ov); setf(c, OF, ov); return; }
    case 0x70 ... 0x7F: { int8_t d = (int8_t)f8(c); if (cc(c, op & 15)) c->eip += d; return; }
    case 0x80: case 0x81: case 0x83: {
        int sz = op == 0x80 ? 1 : osz; modrm(c, &m, segb);
        uint32_t imm = op == 0x81 ? (sz == 4 ? f32(c) : f16(c)) : (uint32_t)(int32_t)(int8_t)f8(c);
        uint32_t x = get_rm(c, &m, sz), r = alu(c, m.reg, x, imm, sz); if (m.reg != 7) set_rm(c, &m, r, sz); return; }
    case 0x84: case 0x85: { int sz = op == 0x84 ? 1 : osz; modrm(c, &m, segb); alu(c, 4, get_rm(c, &m, sz), get_reg(c, m.reg, sz), sz); return; }
    case 0x86: case 0x87: { int sz = op == 0x86 ? 1 : osz; modrm(c, &m, segb); uint32_t a = get_rm(c, &m, sz), b = get_reg(c, m.reg, sz); set_rm(c, &m, b, sz); set_reg(c, m.reg, a, sz); return; }
    case 0x88: case 0x89: { int sz = op == 0x88 ? 1 : osz; modrm(c, &m, segb); set_rm(c, &m, get_reg(c, m.reg, sz), sz); return; }
    case 0x8A: case 0x8B: { int sz = op == 0x8A ? 1 : osz; modrm(c, &m, segb); set_reg(c, m.reg, get_rm(c, &m, sz), sz); return; }
    case 0x8D: modrm(c, &m, 0); set_reg(c, m.reg, m.ea, osz); return;
    case 0x8F: { modrm(c, &m, segb); uint32_t v = pop32(c); if (m.mod != 3) { /* ea computed before pop; fine for non-esp bases */ } set_rm(c, &m, v, 4); return; }
    case 0x90: return;
    case 0x91 ... 0x97: { int r = op & 7; uint32_t a = get_reg(c, EAX, osz), b = get_reg(c, r, osz); set_reg(c, EAX, b, osz); set_reg(c, r, a, osz); return; }
    case 0x98: if (osz == 4) c->r[EAX] = (uint32_t)(int32_t)(int16_t)c->r[EAX]; else set_reg(c, EAX, (uint32_t)(int32_t)(int8_t)c->r[EAX], 2); return;
    case 0x99: if (osz == 4) c->r[EDX] = (int32_t)c->r[EAX] < 0 ? 0xFFFFFFFFu : 0; else set_reg(c, EDX, (int16_t)c->r[EAX] < 0 ? 0xFFFF : 0, 2); return;
    case 0x9B: return;
    case 0x9C: push32(c, (c->eflags & 0xFFFF) | 2); return;
    case 0x9D: { uint32_t v = pop32(c); c->eflags = (c->eflags & ~0xFD5u) | (v & 0xFD5u); return; }
    case 0x9E: { uint32_t ah = (c->r[EAX] >> 8) & 0xFF; c->eflags = (c->eflags & ~0xD5u) | (ah & 0xD5u); return; }
    case 0x9F: set_reg(c, 4, (c->eflags & 0xD5) | 2, 1); return;
    case 0xA0: set_reg(c, EAX, rd8(c, f32(c) + segb), 1); return;
    case 0xA1: set_reg(c, EAX, rdsz(c, f32(c) + segb, osz), osz); return;
    case 0xA2: wr8(c, f32(c) + segb, c->r[EAX]); return;
    case 0xA3: wrsz(c, f32(c) + segb, get_reg(c, EAX, osz), osz); return;
    case 0xA4: case 0xA5: case 0xA6: case 0xA7: case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF: {
        int sz = (op & 1) ? osz : 1; int32_t d = (c->eflags & DF) ? -sz : sz;
        int kind = op & 0xFE;
        for (;;) {
            if (rep && c->r[ECX] == 0) break;
            switch (kind) {
            case 0xA4: wrsz(c, c->r[EDI], rdsz(c, c->r[ESI] + segb, sz), sz); c->r[ESI] += d; c->r[EDI] += d; break;
            case 0xAA: wrsz(c, c->r[EDI], get_reg(c, EAX, sz), sz); c->r[EDI] += d; break;
            case 0xAC: set_reg(c, EAX, rdsz(c, c->r[ESI] + segb, sz), sz); c->r[ESI] += d; break;
            case 0xA6: alu(c, 7, rdsz(c, c->r[ESI] + segb, sz), rdsz(c, c->r[EDI], sz), sz); c->r[ESI] += d; c->r[EDI] += d; break;
            default: alu(c, 7, get_reg(c, EAX, sz), rdsz(c, c->r[EDI], sz), sz); c->r[EDI] += d; break;
            }
            if (!rep) break;
            c->r[ECX]--;
            if (kind == 0xA6 || kind == 0xAE) {
                int zf = (c->eflags & ZF) != 0;
                if (rep == 1 && !zf) break;
                if (rep == 2 && zf) break;
            }
        }
        return; }
    case 0xA8: alu(c, 4, c->r[EAX] & 0xFF, f8(c), 1); return;
    case 0xA9: { uint32_t imm = osz == 4 ? f32(c) : f16(c); alu(c, 4, get_reg(c, EAX, osz), imm, osz); return; }
    case 0xB0 ... 0xB7: set_reg(c, op & 7, f8(c), 1); return;
    case 0xB8 ... 0xBF: set_reg(c, op & 7, osz == 4 ? f32(c) : f16(c), osz); return;
    case 0xC0: case 0xC1: { int sz = op == 0xC0 ? 1 : osz; modrm(c, &m, segb); uint32_t v = get_rm(c, &m, sz); int n = f8(c); set_rm(c, &m, shift(c, m.reg, v, n, sz), sz); return; }
    case 0xD0: case 0xD1: { int sz = op == 0xD0 ? 1 : osz; modrm(c, &m, segb); uint32_t v = get_rm(c, &m, sz); set_rm(c, &m, shift(c, m.reg, v, 1, sz), sz); return; }
    case 0xD2: case 0xD3: { int sz = op == 0xD2 ? 1 : osz; modrm(c, &m, segb); uint32_t v = get_rm(c, &m, sz); set_rm(c, &m, shift(c, m.reg, v, c->r[ECX] & 0xFF, sz), sz); return; }
    case 0xC2: { uint16_t n = f16(c); c->eip = pop32(c); c->r[ESP] += n; XF(1, c->eip0, c->eip, c->r[ESP]); return; }
    case 0xC3: c->eip = pop32(c); XF(1, c->eip0, c->eip, c->r[ESP]); return;
    case 0xC6: case 0xC7: { int sz = op == 0xC6 ? 1 : osz; modrm(c, &m, segb); uint32_t imm = sz == 4 ? f32(c) : sz == 2 ? f16(c) : f8(c); set_rm(c, &m, imm, sz); return; }
    case 0xC9: c->r[ESP] = c->r[EBP]; c->r[EBP] = pop32(c); XF(5, c->eip0, c->r[EBP], c->r[ESP]); return;
    case 0xCC: fault(c, 0, "int3"); return;
    case 0xD8 ... 0xDF: fpu(c, op, segb); return;
    case 0xE0: case 0xE1: case 0xE2: { int8_t d = (int8_t)f8(c); c->r[ECX]--; int zf = (c->eflags & ZF) != 0; int t = c->r[ECX] != 0; if (op == 0xE0) t = t && !zf; else if (op == 0xE1) t = t && zf; if (t) c->eip += d; return; }
    case 0xE3: { int8_t d = (int8_t)f8(c); if (c->r[ECX] == 0) c->eip += d; return; }
    case 0xE8: { uint32_t d = f32(c); push32(c, c->eip); c->eip += d; XF(2, c->eip0, c->eip, c->r[ESP]); return; }
    case 0xE9: { uint32_t d = f32(c); c->eip += d; return; }
    case 0xEB: { int8_t d = (int8_t)f8(c); c->eip += d; return; }
    case 0xF5: c->eflags ^= CF; return;
    case 0xF8: c->eflags &= ~CF; return;
    case 0xF9: c->eflags |= CF; return;
    case 0xFC: c->eflags &= ~DF; return;
    case 0xFD: c->eflags |= DF; return;
    case 0xF6: case 0xF7: modrm(c, &m, segb); group3(c, &m, op == 0xF6 ? 1 : osz); return;
    case 0xFE: { modrm(c, &m, segb); uint32_t v = get_rm(c, &m, 1), cf = c->eflags & CF; uint32_t r = alu(c, m.reg ? 5 : 0, v, 1, 1); c->eflags = (c->eflags & ~CF) | cf; set_rm(c, &m, r, 1); return; }
    case 0xFF: {
        modrm(c, &m, segb);
        switch (m.reg) {
        case 0: case 1: { uint32_t v = get_rm(c, &m, osz), cf = c->eflags & CF; uint32_t r = alu(c, m.reg ? 5 : 0, v, 1, osz); c->eflags = (c->eflags & ~CF) | cf; set_rm(c, &m, r, osz); return; }
        case 2: { uint32_t t = get_rm(c, &m, 4); push32(c, c->eip); c->eip = t; XF(3, c->eip0, t, c->r[ESP]); return; }
        case 4: c->eip = get_rm(c, &m, 4); XF(4, c->eip0, c->eip, c->r[ESP]); return;
        case 6: { uint32_t v = get_rm(c, &m, 4); push32(c, v); return; }
        default: fault(c, 0, "bad FF group"); }
        return; }
    default: fault(c, op, "unimplemented opcode"); return;
    }

twobyte:
    op = f8(c);
    switch (op) {
    case 0x0B: fault(c, 0, "ud2"); return;
    case 0x31: { uint64_t t = c->icount * 8; c->r[EAX] = (uint32_t)t; c->r[EDX] = (uint32_t)(t >> 32); return; }
    case 0xA2: { uint32_t leaf = c->r[EAX]; if (leaf == 0) { c->r[EAX] = 1; c->r[EBX] = 0x756e6547; c->r[EDX] = 0x49656e69; c->r[ECX] = 0x6c65746e; } else { c->r[EAX] = 0x543; c->r[EBX] = 0; c->r[ECX] = 0; c->r[EDX] = 1; } return; }
    case 0x40 ... 0x4F: { modrm(c, &m, segb); uint32_t v = get_rm(c, &m, osz); if (cc(c, op & 15)) set_reg(c, m.reg, v, osz); return; }
    case 0x80 ... 0x8F: { uint32_t d = f32(c); if (cc(c, op & 15)) c->eip += d; return; }
    case 0x90 ... 0x9F: modrm(c, &m, segb); set_rm(c, &m, cc(c, op & 15) ? 1 : 0, 1); return;
    case 0xA3: case 0xAB: case 0xB3: case 0xBB: {
        modrm(c, &m, segb); int sz = osz; int bit = get_reg(c, m.reg, sz) & (8 * sz - 1);
        uint32_t v = get_rm(c, &m, sz); setf(c, CF, (v >> bit) & 1);
        if (op == 0xAB) v |= 1u << bit; else if (op == 0xB3) v &= ~(1u << bit); else if (op == 0xBB) v ^= 1u << bit;
        if (op != 0xA3) set_rm(c, &m, v, sz); return; }
    case 0xBA: {
        modrm(c, &m, segb); int sz = osz; int bit = f8(c) & (8 * sz - 1); uint32_t v = get_rm(c, &m, sz); setf(c, CF, (v >> bit) & 1);
        if (m.reg == 5) v |= 1u << bit; else if (m.reg == 6) v &= ~(1u << bit); else if (m.reg == 7) v ^= 1u << bit;
        if (m.reg >= 5) set_rm(c, &m, v, sz); return; }
    case 0xA4: case 0xA5: case 0xAC: case 0xAD: {
        modrm(c, &m, segb); uint32_t d = get_rm(c, &m, 4), s = c->r[m.reg]; int n = (op & 1) ? (c->r[ECX] & 31) : f8(c) & 31;
        if (n) { uint32_t r; int cf;
            if (op < 0xA8) { r = (d << n) | (s >> (32 - n)); cf = (d >> (32 - n)) & 1; }
            else { r = (d >> n) | (s << (32 - n)); cf = (d >> (n - 1)) & 1; }
            setf(c, CF, cf); setf(c, OF, ((r ^ d) >> 31) & 1); szp(c, r, 4); set_rm(c, &m, r, 4); }
        return; }
    case 0xAF: { modrm(c, &m, segb); int32_t y = (int32_t)get_rm(c, &m, osz), x = (int32_t)get_reg(c, m.reg, osz);
        if (osz == 2) { x = (int16_t)x; y = (int16_t)y; }
        int64_t r = (int64_t)x * y; set_reg(c, m.reg, (uint32_t)r, osz);
        int ov = osz == 4 ? r != (int32_t)r : r != (int16_t)r; setf(c, CF, ov); setf(c, OF, ov); return; }
    case 0xB0: case 0xB1: { int sz = op == 0xB0 ? 1 : osz; modrm(c, &m, segb); uint32_t d = get_rm(c, &m, sz);
        alu(c, 7, get_reg(c, EAX, sz), d, sz);
        if (c->eflags & ZF) set_rm(c, &m, get_reg(c, m.reg, sz), sz); else set_reg(c, EAX, d, sz); return; }
    case 0xC0: case 0xC1: { int sz = op == 0xC0 ? 1 : osz; modrm(c, &m, segb); uint32_t d = get_rm(c, &m, sz), s = get_reg(c, m.reg, sz);
        uint32_t r = alu(c, 0, d, s, sz); set_reg(c, m.reg, d, sz); set_rm(c, &m, r, sz); return; }
    case 0xB6: case 0xB7: { modrm(c, &m, segb); uint32_t v = get_rm(c, &m, op == 0xB6 ? 1 : 2); set_reg(c, m.reg, v, osz); return; }
    case 0xBE: { modrm(c, &m, segb); uint32_t v = (uint32_t)(int32_t)(int8_t)get_rm(c, &m, 1); set_reg(c, m.reg, v, osz); return; }
    case 0xBF: { modrm(c, &m, segb); uint32_t v = (uint32_t)(int32_t)(int16_t)get_rm(c, &m, 2); set_reg(c, m.reg, v, osz); return; }
    case 0xBC: case 0xBD: { modrm(c, &m, segb); uint32_t v = get_rm(c, &m, osz);
        if (v == 0) { setf(c, ZF, 1); } else { setf(c, ZF, 0); set_reg(c, m.reg, op == 0xBC ? (uint32_t)__builtin_ctz(v) : (uint32_t)(31 - __builtin_clz(v)), osz); } return; }
    case 0xC8 ... 0xCF: c->r[op & 7] = __builtin_bswap32(c->r[op & 7]); return;
    default: fault(c, 0x0F00 | op, "unimplemented 0F opcode"); return;
    }
}

static uint8_t hookbit[0x800000]; static uint32_t hook_addr[16]; static int (*hook_fn[16])(CPU *); static int nhooks = 0;
void cpu_add_hook(uint32_t addr, int (*fn)(CPU *)) { if (nhooks < 16 && addr - 0x10000000u < 0x800000u) { hook_addr[nhooks] = addr; hook_fn[nhooks++] = fn; hookbit[addr - 0x10000000u] = 1; } }
static uint32_t prof_cnt[1 << 20];
void cpu_prof_dump(void) {
    uint64_t tot = 0; for (int i = 0; i < (1 << 20); i++) tot += prof_cnt[i];
    for (int k = 0; k < 28; k++) { int best = -1; uint32_t bv = 0; for (int i = 0; i < (1 << 20); i++) if (prof_cnt[i] > bv) { bv = prof_cnt[i]; best = i; }
        if (best < 0) break; fprintf(stderr, "  [prof] %08x  %5.2f%%\n", 0x10000000u + ((uint32_t)best << 5), 100.0 * bv / tot); prof_cnt[best] = 0; }
}
void cpu_run(CPU *c, uint64_t max_instr) {
    jmp_buf saved; memcpy(saved, jb, sizeof jb);
    if (setjmp(jb)) { memcpy(jb, saved, sizeof jb); return; }
    while (!c->halted && max_instr--) {
        if (c->eip == c->stop_eip) { c->halted = 1; break; }
        if (c->eip == c->thread_ret && c->sched) { c->sched(c, 2); continue; }
        { uint32_t ho = c->eip - 0x10000000u; if (ho < 0x800000u && hookbit[ho] && !c->hook_off) { int hd = 0; for (int k = 0; k < nhooks; k++) if (hook_addr[k] == c->eip) { hd = hook_fn[k](c); break; } if (hd) continue; } }
        if (c->eip >= c->stub_lo && c->eip < c->stub_hi) {
            c->hle(c);
            if (c->yield && c->sched && !c->nosched) { c->yield = 0; c->tick = 0; c->sched(c, 1); }
            continue;
        }
        if (c->ntrace) for (int i = 0; i < c->ntrace; i++) if (c->eip == c->trace_addr[i]) { static int lim[16]; if (lim[i]++ < 40) fprintf(stderr, "  [bp %08x] arg0=%08x arg1=%08x eax=%08x ret=%08x\n", c->eip, m_rd32(c, c->r[ESP] + 4), m_rd32(c, c->r[ESP] + 8), c->r[EAX], m_rd32(c, c->r[ESP])); }
        if (c->prof && (c->icount % 1009) == 0 && c->eip >= 0x10000000u && c->eip < 0x10000000u + (32u << 20)) prof_cnt[(c->eip - 0x10000000u) >> 5]++;
        step(c);
        if (c->slice && ++c->tick >= c->slice) { c->tick = 0; if (c->sched && !c->nosched) c->sched(c, 0); }
    }
    memcpy(jb, saved, sizeof jb);
}
