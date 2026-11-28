#include "host.h"
void host_music_play(const char *p, int64_t d) { (void)p; (void)d; }
void host_music_stop(void) {}
void host_sfx_play(uint32_t id, const uint8_t *pcm, uint32_t len, int ch, int rate, int bits, int loop, int vol) { (void)id; (void)pcm; (void)len; (void)ch; (void)rate; (void)bits; (void)loop; (void)vol; }
void host_sfx_stop(uint32_t id) { (void)id; }
int  host_video_open(const char *p, int *w, int *h, double *f) { (void)p; (void)w; (void)h; (void)f; return 0; }
int  host_video_read(uint16_t *b, int w, int h) { (void)b; (void)w; (void)h; return 0; }
void host_video_close(void) {}
