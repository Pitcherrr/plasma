// WSOLA (Waveform Similarity Overlap-Add) time-stretch: fixed 10 ms synthesis hop at 48 kHz,
// analysis hop = hop * speed, with a +/-10 ms similarity search around the ideal position so
// adjacent 20 ms Hann frames overlap phase-coherently. Pitch stays original at any speed.
#include "bp_stretch.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define BP_ST_HS 480  // synthesis hop (10 ms @ 48 kHz)
#define BP_ST_L 960   // Hann frame length (20 ms)
#define BP_ST_S 480   // similarity search radius (10 ms)

struct BpStretch {
  int ch;
  double speed;
  int ha;             // analysis hop in samples (scaled by speed)
  int16_t *win;       // Hann window * 32768 (Q15), length L
  int16_t *in;        // buffered interleaved input
  size_t in_len;      // frames in `in`
  size_t in_cap;
  int64_t base;       // absolute frame index of in[0]
  int64_t frame_idx;  // next synthesis frame number k
  int16_t *tmpl;      // continuation template (HS frames, interleaved) from previous frame
  int have_tmpl;
  int16_t *tail;      // overlap-add tail (HS frames, interleaved)
  int16_t *frame;     // scratch frame (L frames, interleaved)
  int16_t *out;       // scratch output (HS frames, interleaved)
  int eof;
  int emitted_any;
  int finished;
};

static void st_sample(const BpStretch *st, int64_t abs, int16_t *dst) {
  // Reads one frame of `ch` samples at absolute index `abs`; zero outside buffered input.
  if (abs < st->base || abs >= st->base + (int64_t)st->in_len) {
    memset(dst, 0, sizeof(int16_t) * (size_t)st->ch);
    return;
  }
  const int16_t *p = st->in + (size_t)(abs - st->base) * (size_t)st->ch;
  memcpy(dst, p, sizeof(int16_t) * (size_t)st->ch);
}

static int64_t corr_at(const BpStretch *st, int64_t a, int ch) {
  int64_t sum = 0;
  int have = 0;
  for (int i = 0; i < BP_ST_HS; i++) {
    if (a + i >= st->base && a + i < st->base + (int64_t)st->in_len) {
      const int16_t *p = st->in + (size_t)(a + i - st->base) * (size_t)ch;
      const int16_t *t = st->tmpl + (size_t)i * (size_t)ch;
      for (int c = 0; c < ch; c++) sum += (int64_t)p[c] * (int64_t)t[c];
      have++;
    }
  }
  if (have == 0) return 0;
  return sum;
}

static int emit_frames(BpStretch *st, BpStretchEmit emit, void *ctx, int frames) {
  if (frames <= 0) return 0;
  st->emitted_any = 1;
  return emit(ctx, st->out, frames);
}

static void discard_before(BpStretch *st, int64_t abs) {
  if (abs <= st->base) return;
  int64_t drop = abs - st->base;
  if (drop > (int64_t)st->in_len) drop = (int64_t)st->in_len;
  if (drop <= 0) return;
  size_t remain = st->in_len - (size_t)drop;
  if (remain > 0)
    memmove(st->in, st->in + (size_t)drop * (size_t)st->ch,
            remain * (size_t)st->ch * sizeof(int16_t));
  st->in_len = remain;
  st->base += drop;
}

// Generate as many synthesis frames as currently possible. Returns 0 ok, 1 abort, -1 error.
static int st_generate(BpStretch *st, BpStretchEmit emit, void *ctx) {
  int ch = st->ch;
  int64_t avail = st->base + (int64_t)st->in_len;
  for (;;) {
    if (st->finished) return 0;
    int64_t ideal = st->frame_idx * (int64_t)st->ha;
    if (st->eof) {
      if (ideal >= avail) break;
    } else {
      // Wait for enough lookahead for the full search window plus one frame.
      if (avail < ideal + BP_ST_S + BP_ST_L) break;
    }
    int64_t a_min = ideal - BP_ST_S;
    if (a_min < 0) a_min = 0;
    int64_t a_max;
    if (st->eof) {
      a_max = avail - BP_ST_HS;
      if (a_max < 0) a_max = 0;
    } else {
      a_max = avail - BP_ST_L;
    }
    if (st->frame_idx == 0 || !st->have_tmpl) {
      a_min = a_max = 0;
    } else if (a_max < a_min) {
      a_max = a_min;
    }
    int64_t a = a_min;
    if (st->frame_idx > 0 && st->have_tmpl && a_max > a_min) {
      int64_t best_a = a_min;
      int64_t best = INT64_MIN;
      int step = (a_max - a_min) > 8 ? 2 : 1;
      for (int64_t cand = a_min; cand <= a_max; cand += step) {
        int64_t c = corr_at(st, cand, ch);
        if (c > best || best == INT64_MIN) {
          best = c;
          best_a = cand;
        }
      }
      int64_t lo = best_a - step, hi = best_a + step;
      if (lo < a_min) lo = a_min;
      if (hi > a_max) hi = a_max;
      for (int64_t cand = lo; cand <= hi; cand++) {
        int64_t c = corr_at(st, cand, ch);
        if (c > best) {
          best = c;
          best_a = cand;
        }
      }
      a = best_a;
    }
    // Build the windowed frame from `a` (zero-padded past the available input).
    for (int i = 0; i < BP_ST_L; i++) {
      int16_t tmp[32];
      int16_t *dst = st->frame + (size_t)i * (size_t)ch;
      if (ch <= 32) {
        st_sample(st, a + i, tmp);
        for (int c = 0; c < ch; c++) {
          int32_t v = (int32_t)tmp[c] * (int32_t)st->win[i];
          dst[c] = (int16_t)(v >> 15);
        }
      } else {
        for (int c = 0; c < ch; c++) dst[c] = 0;
      }
    }
    // Overlap-add: output the first HS frames, keep the windowed second half as tail.
    for (int i = 0; i < BP_ST_HS; i++) {
      int16_t *o = st->out + (size_t)i * (size_t)ch;
      int16_t *t = st->tail + (size_t)i * (size_t)ch;
      const int16_t *fr = st->frame + (size_t)i * (size_t)ch;
      const int16_t *fr2 = st->frame + (size_t)(i + BP_ST_HS) * (size_t)ch;
      for (int c = 0; c < ch; c++) {
        int32_t v = (int32_t)t[c] + (int32_t)fr[c];
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        o[c] = (int16_t)v;
        t[c] = fr2[c];
      }
    }
    // Save the natural continuation after this frame for the next similarity search.
    for (int i = 0; i < BP_ST_HS; i++) {
      int16_t tmp[32];
      int16_t *dst = st->tmpl + (size_t)i * (size_t)ch;
      if (ch <= 32) {
        st_sample(st, a + BP_ST_HS + i, tmp);
        for (int c = 0; c < ch; c++) dst[c] = tmp[c];
      } else {
        for (int c = 0; c < ch; c++) dst[c] = 0;
      }
    }
    st->have_tmpl = 1;
    st->frame_idx++;
    int er = emit_frames(st, emit, ctx, BP_ST_HS);
    if (er != 0) return er > 0 ? 1 : -1;
    int64_t next_ideal = st->frame_idx * (int64_t)st->ha;
    int64_t keep = next_ideal - BP_ST_S;
    if (keep > 0) discard_before(st, keep);
  }
  return 0;
}

BpStretch *bp_stretch_new(int channels, double speed) {
  if (channels < 1 || channels > 32) return NULL;
  if (!(speed > 0.01)) speed = 1.0;
  BpStretch *st = calloc(1, sizeof(*st));
  if (!st) return NULL;
  st->ch = channels;
  st->speed = speed;
  st->ha = (int)lround((double)BP_ST_HS * speed);
  if (st->ha < 16) st->ha = 16;
  st->win = malloc(sizeof(int16_t) * BP_ST_L);
  st->tmpl = calloc((size_t)BP_ST_HS * (size_t)channels, sizeof(int16_t));
  st->tail = calloc((size_t)BP_ST_HS * (size_t)channels, sizeof(int16_t));
  st->frame = calloc((size_t)BP_ST_L * (size_t)channels, sizeof(int16_t));
  st->out = calloc((size_t)BP_ST_HS * (size_t)channels, sizeof(int16_t));
  if (!st->win || !st->tmpl || !st->tail || !st->frame || !st->out) {
    bp_stretch_free(st);
    return NULL;
  }
  for (int i = 0; i < BP_ST_L; i++) {
    double w = 0.5 - 0.5 * cos(2.0 * 3.14159265358979323846 * (double)i / (double)BP_ST_L);
    st->win[i] = (int16_t)lround(w * 32767.0);
  }
  return st;
}

void bp_stretch_free(BpStretch *st) {
  if (!st) return;
  free(st->win);
  free(st->in);
  free(st->tmpl);
  free(st->tail);
  free(st->frame);
  free(st->out);
  free(st);
}

int bp_stretch_push(BpStretch *st, const int16_t *in, int frames, BpStretchEmit emit,
                    void *ctx) {
  if (!st || frames <= 0) return 0;
  size_t need = st->in_len + (size_t)frames;
  if (need > st->in_cap) {
    size_t ncap = st->in_cap ? st->in_cap : 4096;
    while (ncap < need) ncap = ncap + ncap / 2 + 1024;
    int16_t *nb = realloc(st->in, ncap * (size_t)st->ch * sizeof(int16_t));
    if (!nb) return -1;
    st->in = nb;
    st->in_cap = ncap;
  }
  memcpy(st->in + st->in_len * (size_t)st->ch, in,
         (size_t)frames * (size_t)st->ch * sizeof(int16_t));
  st->in_len += (size_t)frames;
  return st_generate(st, emit, ctx);
}

int bp_stretch_flush(BpStretch *st, BpStretchEmit emit, void *ctx) {
  if (!st) return 0;
  st->eof = 1;
  int r = st_generate(st, emit, ctx);
  if (r != 0) return r;
  if (st->finished) return 0;
  // Emit the remaining overlap-add tail so the stream decays naturally to silence.
  if (st->emitted_any) {
    int er = emit(ctx, st->tail, BP_ST_HS);
    if (er != 0) return er > 0 ? 1 : -1;
  } else {
    // No full synthesis frame was produced (tiny input): emit nothing.
  }
  st->finished = 1;
  return 0;
}
