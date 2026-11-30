#include "host.h"
void host_music_play(int id, const char *p, int64_t d, int64_t st) { (void)id; (void)p; (void)d; (void)st; }
void host_music_stop(int id) { (void)id; }
void host_music_volume(int id, int v) { (void)id; (void)v; }
void host_sfx_play(uint32_t id, const uint8_t *pcm, uint32_t len, int ch, int rate, int bits, int loop, int vol) { (void)id; (void)pcm; (void)len; (void)ch; (void)rate; (void)bits; (void)loop; (void)vol; }
void host_sfx_stop(uint32_t id) { (void)id; }
int  host_video_open(const char *p, int *w, int *h, double *f) { (void)p; (void)w; (void)h; (void)f; return 0; }
int  host_video_read(uint16_t *b, int w, int h) { (void)b; (void)w; (void)h; return 0; }
void host_video_close(void) {}
