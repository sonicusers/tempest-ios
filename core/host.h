/* Host interface: implemented by the platform shell (iOS app) or by host_stub.c on desktop. */
#pragma once
#include <stdint.h>
/* music: one independent player per DirectShow graph id; Pause = stop + remember position, Run = play from start_100ns */
void host_music_play(int id, const char *path, int64_t dur_100ns, int64_t start_100ns);
void host_music_stop(int id);
/* IBasicAudio::put_Volume of a graph (1/100 dB attenuation, 0 = full, -10000 = silent): the game fades / mutes its BGM with it */
void host_music_volume(int id, int vol_db100);
void host_sfx_play(uint32_t id, const uint8_t *pcm, uint32_t len, int ch, int rate, int bits, int loop, int vol_db100);
void host_sfx_stop(uint32_t id);
/* video: path is the game's resolved file; the host decides how to decode it. returns 1 on success */
int  host_video_open(const char *path, int *w, int *h, double *fps);
int  host_video_read(uint16_t *rgb565, int w, int h);        /* next frame, 1 = got a frame, 0 = end */
void host_video_close(void);
/* skip request from the shell: the next IDirectDrawStreamSample::Update of the running video reports end-of-stream */
extern volatile int tmu_video_skip_req;
void tmu_video_skip(void);
