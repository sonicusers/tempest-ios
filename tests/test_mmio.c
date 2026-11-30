// Usage (PC): gcc -O1 -w -Icore -DAUDIO_INC='"core/audio.inc"' -o t_mmio tests/test_mmio.c core/host_stub.c
//             ./t_mmio <Tempest>/EFF/e.pak <file offset of a RIFF/WAVE inside the pak> <data chunk size> <byte sum of the data chunk>
// Replays the engine's WAV-from-PAK read sequence (loader 0x10031800, 0x10032050, 0x10032090) against the HLE mmio implementation.
#include "x86.h"
#include "host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ARG(n) m_rd32(c, c->r[ESP] + 4 + 4 * (n))
#define STR(a) ((const char *)(c->mem + (a)))
static uint32_t heap = 0x100000;
static uint32_t hp_alloc(CPU *c, uint32_t sz) { uint32_t p = heap; heap += (sz + 15) & ~15u; return p; }
static void hp_free(CPU *c, uint32_t p) { (void)c; (void)p; }
static int files_log = 0;
static int resolve_path(const char *w, char *out, size_t n) { snprintf(out, n, "%s", w); return 1; }
#include AUDIO_INC
static CPU cpu;
static uint32_t call(uint32_t (*fn)(CPU *), int n, ...) {
    CPU *c = &cpu; uint32_t a[12]; __builtin_va_list ap; __builtin_va_start(ap, n); for (int i = 0; i < n; i++) a[i] = __builtin_va_arg(ap, uint32_t); __builtin_va_end(ap);
    c->r[ESP] = 0x1F0000; for (int i = n - 1; i >= 0; i--) { c->r[ESP] -= 4; m_wr32(c, c->r[ESP], a[i]); } c->r[ESP] -= 4; m_wr32(c, c->r[ESP], 0xdeadbeef);
    return fn(c);
}
int main(int argc, char **argv) {
    const char *path = argv[1]; long off = atol(argv[2]); uint32_t exp_size = (uint32_t)atol(argv[3]); unsigned exp_sum = (unsigned)strtoul(argv[4], 0, 10);
    cpu.mem = calloc(1, 0x400000); cpu.memsz = 0x400000; CPU *c = &cpu;
    uint32_t pathp = 0x2000; strcpy((char *)c->mem + pathp, path);
    uint32_t h = call(w_mmioOpenA, 3, pathp, 0, 0x10000); if (!h) { puts("open failed"); return 2; }
    call(w_mmioSeek, 3, h, (uint32_t)off, 0);
    uint32_t riff = 0x3000, fmt = 0x3040, data = 0x3080, info = 0x30C0;
    memset(c->mem + riff, 0, 64); m_wr32(c, riff + 8, 0x45564157);                       /* fccType 'WAVE' */
    uint32_t r = call(w_mmioDescend, 4, h, riff, 0, 0x20); printf("descend RIFF: rc=%u  cksize=%u dwDataOffset=%u (file offset %ld, expect %ld)\n", r, m_rd32(c, riff + 4), m_rd32(c, riff + 12), off, off + 8);
    m_wr32(c, fmt, 0x20746D66); r = call(w_mmioDescend, 4, h, fmt, riff, 0x10); printf("descend fmt : rc=%u  size=%u\n", r, m_rd32(c, fmt + 4));
    call(w_mmioAscend, 3, h, fmt, 0);
    /* what loader function 0x10032050 does: seek to RIFF.dwDataOffset + 4, then find the 'data' chunk inside the RIFF */
    call(w_mmioSeek, 3, h, m_rd32(c, riff + 12) + 4, 0);
    memset(c->mem + data, 0, 64); m_wr32(c, data, 0x61746164);
    r = call(w_mmioDescend, 4, h, data, riff, 0x10); uint32_t dsz = m_rd32(c, data + 4);
    printf("descend data: rc=%u  size=%u (expect %u) -> %s\n", r, dsz, exp_size, (r == 0 && dsz == exp_size) ? "OK" : "FAIL");
    if (r != 0) return 1;
    /* what loader function 0x10032090 does: mmioGetInfo + byte copy through the mmio buffer with mmioAdvance */
    call(w_mmioGetInfo, 3, h, info, 0);
    unsigned sum = 0; uint32_t got = 0;
    while (got < dsz) {
        uint32_t next = m_rd32(c, info + 28), end = m_rd32(c, info + 32);
        if (next == end) { call(w_mmioAdvance, 3, h, info, 0); next = m_rd32(c, info + 28); end = m_rd32(c, info + 32); if (next == end) break; }
        sum += c->mem[next]; m_wr32(c, info + 28, next + 1); got++;
    }
    call(w_mmioSetInfo, 3, h, info, 0);
    printf("copied %u bytes, byte-sum %u (expect %u) -> %s\n", got, sum, exp_sum, (got == dsz && sum == exp_sum) ? "OK" : "FAIL");
    return (got == dsz && sum == exp_sum) ? 0 : 1;
}
