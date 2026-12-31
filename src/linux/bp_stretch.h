// Streaming WSOLA time-stretcher for pitch-preserving playback speed (S16 interleaved at
// 48 kHz). Output has `speed` times as many samples as input while keeping the original pitch.
#ifndef BP_STRETCH_H
#define BP_STRETCH_H
#include <stdint.h>

typedef struct BpStretch BpStretch;
typedef int (*BpStretchEmit)(void *ctx, const int16_t *samples, int frames);

BpStretch *bp_stretch_new(int channels, double speed);
void bp_stretch_free(BpStretch *st);
// Feed decoded native-pitch samples. Returns 0 ok, 1 aborted by callback, -1 error.
int bp_stretch_push(BpStretch *st, const int16_t *in, int frames, BpStretchEmit emit, void *ctx);
// Drain buffered frames at end of input. Returns 0 ok, 1 aborted, -1 error.
int bp_stretch_flush(BpStretch *st, BpStretchEmit emit, void *ctx);
#endif
