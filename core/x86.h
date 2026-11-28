// x86-32 interpreter core (integer + x87) for running Tempest's dllmain.dll
#pragma once
#include <stdint.h>
#include <string.h>

typedef struct CPU CPU;
struct CPU {
    uint32_t r[8];          // EAX ECX EDX EBX ESP EBP ESI EDI
    uint32_t eip, eip0;
    uint32_t eflags;
    uint32_t fs_base;
    double   st[8];
    int      top;
    uint16_t fsw, fcw;
    uint8_t *mem;
    uint32_t memsz;
    int      halted;        // 0 running, 1 normal stop, 2 fault, 3 hle stop
    uint64_t icount;
    uint32_t stop_eip;      // run loop stops when eip reaches this
    uint32_t stub_lo, stub_hi;
    void   (*hle)(CPU *);   // called when eip is inside [stub_lo, stub_hi); must perform the return itself
    uint32_t fault_addr;
    int tick, slice, yield, nosched;
    uint32_t thread_ret;
    uint32_t trace_addr[16]; int ntrace;
    int prof, hook_off;
    void (*sched)(CPU *, int reason);   /* 0 timeslice, 1 yield, 2 thread exit */
};

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };

static inline uint32_t m_rd32(CPU *c, uint32_t a) { uint32_t v = 0; if (a + 3 < c->memsz) memcpy(&v, c->mem + a, 4); return v; }
static inline uint16_t m_rd16(CPU *c, uint32_t a) { uint16_t v = 0; if (a + 1 < c->memsz) memcpy(&v, c->mem + a, 2); return v; }
static inline uint8_t  m_rd8 (CPU *c, uint32_t a) { return a < c->memsz ? c->mem[a] : 0; }
static inline void m_wr32(CPU *c, uint32_t a, uint32_t v) { if (a + 3 < c->memsz) memcpy(c->mem + a, &v, 4); }
static inline void m_wr16(CPU *c, uint32_t a, uint16_t v) { if (a + 1 < c->memsz) memcpy(c->mem + a, &v, 2); }
static inline void m_wr8 (CPU *c, uint32_t a, uint8_t v)  { if (a < c->memsz) c->mem[a] = v; }

void cpu_run(CPU *c, uint64_t max_instr);
void cpu_prof_dump(void);
void cpu_add_hook(uint32_t addr, int (*fn)(CPU *));   /* fn returns 1 when it handled the call (and performed the return) */
