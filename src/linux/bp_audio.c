// Audio playback: a dedicated decode thread opens the file's audio stream with FFmpeg, converts
// it to 48 kHz S16 PCM (resampled to match the playback speed) and streams it through
// PulseAudio/PipeWire's simple API, loaded lazily from libpulse-simple.so.0. The worker's
// audible position (written samples minus reported output latency) is the master clock the
// session uses to schedule video frames.
#include "bp_internal.h"
#include "bp_stretch.h"

#include <dlfcn.h>
#include <errno.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>

// Fixed output device format. Resampling to 48 kHz / speed produces samples that play faster
// (or slower) at the same device rate, so the rate ratio is the actual media speed.
#define BP_AUDIO_RATE 48000
#define BP_AUDIO_CHUNK_FRAMES 960 // 20 ms at 48 kHz
#define BP_AUDIO_MAX_CHANNELS 8

enum {
  BP_AUDIO_IDLE = 0,
  BP_AUDIO_STARTING = 1,
  BP_AUDIO_PLAYING = 2,
  BP_AUDIO_FAILED = 3,
  BP_AUDIO_ENDED = 4, // stream fully written and drained; position keeps extrapolating
};

// Minimal ABI declarations for libpulse-simple (avoids a build-time PulseAudio dependency).
typedef struct {
  int format;
  uint32_t rate;
  uint8_t channels;
} PaSampleSpec;

typedef struct {
  uint32_t maxlength, tlength, prebuf, minreq, fragsize;
} PaBufferAttr;

typedef struct {
  void *(*open_stream)(const char *server, const char *name, int dir, const char *dev,
                       const char *stream_name, const void *ss, const void *map,
                       const void *attr, int *error);
  int (*write)(void *s, const void *data, size_t bytes, int *error);
  int (*drain)(void *s, int *error);
  int (*flush)(void *s, int *error);
  uint64_t (*get_latency)(void *s, int *error);
  void (*free_stream)(void *s);
} PulseApi;

static PulseApi g_pulse;
static int g_pulse_state = 0; // 0 untried, 1 loaded, -1 unavailable

static int pulse_load(void) {
  if (g_pulse_state != 0) return g_pulse_state > 0 ? 0 : -1;
  void *lib = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
  if (!lib) lib = dlopen("libpulse-simple.so", RTLD_NOW | RTLD_LOCAL);
  if (!lib) {
    g_pulse_state = -1;
    return -1;
  }
  void *sym;
  int ok = 1;
#define BP_PA_SYM(field, name)                                                       \
  do {                                                                               \
    sym = dlsym(lib, name);                                                          \
    if (!sym) {                                                                      \
      ok = 0;                                                                        \
    } else {                                                                         \
      memcpy(&g_pulse.field, &sym, sizeof(g_pulse.field));                           \
    }                                                                                \
  } while (0)
  BP_PA_SYM(open_stream, "pa_simple_new");
  BP_PA_SYM(write, "pa_simple_write");
  BP_PA_SYM(drain, "pa_simple_drain");
  BP_PA_SYM(flush, "pa_simple_flush");
  BP_PA_SYM(get_latency, "pa_simple_get_latency");
  BP_PA_SYM(free_stream, "pa_simple_free");
#undef BP_PA_SYM
  if (!ok) {
    dlclose(lib);
    memset(&g_pulse, 0, sizeof(g_pulse));
    g_pulse_state = -1;
    return -1;
  }
  g_pulse_state = 1;
  return 0;
}

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  pthread_t thread;
  int thread_valid;
  uint64_t handle;
  int phase;
  int abort;
  char *path;
  int64_t start_ns;     // media time where output starts
  double speed_target;  // requested playback speed
  double speed;         // media-time advance per output sample (speed ratio)
  int volume_milli;     // 0..2000 (1000 = 100%, above that boosts with clipping)
  int track_ordinal;    // 0-based audio track ordinal, or -1 for "best"
  int preserve_pitch;   // 1 = WSOLA time-stretch (original pitch), 0 = resample pitch shift
  char err[256];
  int64_t last_pos_ns;  // audible media position at last_pos_wall_ns
  uint64_t last_pos_wall_ns;
  int64_t origin_ns;       // media time of the first output sample
  uint64_t start_wall_ns;  // wall time the first output chunk was published
  int64_t end_media_ns;
  uint64_t ended_wall_ns;
} BpAudio;

static BpAudio g_audio = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
    .phase = BP_AUDIO_IDLE,
};

static const char *ff_err(int errnum) {
  static _Thread_local char buf[128];
  av_strerror(errnum, buf, sizeof(buf));
  return buf;
}

static void audio_fail(BpAudio *a, const char *fmt, ...) {
  char msg[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  pthread_mutex_lock(&a->mu);
  if (!a->abort) {
    snprintf(a->err, sizeof(a->err), "%s", msg);
    a->phase = BP_AUDIO_FAILED;
    pthread_cond_broadcast(&a->cv);
  }
  pthread_mutex_unlock(&a->mu);
}

static int audio_is_aborted(BpAudio *a) {
  pthread_mutex_lock(&a->mu);
  int v = a->abort;
  pthread_mutex_unlock(&a->mu);
  return v;
}

static int audio_volume(BpAudio *a) {
  pthread_mutex_lock(&a->mu);
  int v = a->volume_milli;
  pthread_mutex_unlock(&a->mu);
  return v;
}

// Audible media position extrapolated from the last written-latency snapshot.
static int64_t audio_position_locked(uint64_t now) {
  if (g_audio.phase == BP_AUDIO_PLAYING) {
    uint64_t elapsed = now > g_audio.last_pos_wall_ns ? now - g_audio.last_pos_wall_ns : 0;
    int64_t pos = g_audio.last_pos_ns + (int64_t)((double)elapsed * g_audio.speed);
    // Audio cannot play faster than real time: clamp startup buffer bursts where the
    // reported latency briefly underestimates queued data.
    if (g_audio.start_wall_ns != 0) {
      uint64_t wall_elapsed = now > g_audio.start_wall_ns ? now - g_audio.start_wall_ns : 0;
      int64_t max_pos =
          g_audio.origin_ns + (int64_t)((double)wall_elapsed * g_audio.speed);
      if (pos > max_pos) pos = max_pos;
    }
    return pos < 0 ? 0 : pos;
  }
  if (g_audio.phase == BP_AUDIO_ENDED) {
    uint64_t elapsed = now > g_audio.ended_wall_ns ? now - g_audio.ended_wall_ns : 0;
    int64_t pos = g_audio.end_media_ns + (int64_t)((double)elapsed * g_audio.speed);
    return pos < 0 ? 0 : pos;
  }
  return -1;
}

// Write `frames` interleaved S16 stereo/multichannel samples to PulseAudio in 20 ms chunks,
// applying live volume and publishing the audio clock after each chunk. Returns 0 ok,
// 1 aborted, -1 error (failure already recorded).
static int audio_emit(BpAudio *a, void *pa, const uint8_t *buf, int frames, int channels,
                      int64_t *frames_written, int64_t origin_ns, double speed_eff) {
  int frame_bytes = channels * 2;
  int off = 0;
  while (off < frames) {
    if (audio_is_aborted(a)) return 1;
    int n = frames - off;
    if (n > BP_AUDIO_CHUNK_FRAMES) n = BP_AUDIO_CHUNK_FRAMES;
    uint8_t *ptr = (uint8_t *)buf + (size_t)off * (size_t)frame_bytes;
    int vol = audio_volume(a);
    if (vol != 1000) {
      int16_t *s = (int16_t *)ptr;
      size_t count = (size_t)n * (size_t)channels;
      for (size_t i = 0; i < count; i++) {
        int32_t v = ((int32_t)s[i] * vol) / 1000;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        s[i] = (int16_t)v;
      }
    }
    int perr = 0;
    if (g_pulse.write(pa, ptr, (size_t)n * (size_t)frame_bytes, &perr) < 0) {
      audio_fail(a, "PulseAudio write failed (%d)", perr);
      return -1;
    }
    *frames_written += n;
    int lerr = 0;
    uint64_t latency_us = g_pulse.get_latency(pa, &lerr);
    if (getenv("BLOODPLAYER_AUDIO_DEBUG"))
      fprintf(stderr, "audio: write frames=%lld latency_us=%llu lerr=%d\n",
              (long long)*frames_written, (unsigned long long)latency_us, lerr);
    if (lerr != 0) latency_us = 0;
    int64_t written_media =
        (int64_t)((double)(*frames_written) * speed_eff * 1e9 / (double)BP_AUDIO_RATE);
    int64_t latency_media = (int64_t)((double)latency_us * 1000.0 * speed_eff);
    int64_t pos = origin_ns + written_media - latency_media;
    if (pos < 0) pos = 0;
    uint64_t wall = bp_mono_ns();
    pthread_mutex_lock(&a->mu);
    a->last_pos_ns = pos;
    a->last_pos_wall_ns = wall;
    if (a->phase == BP_AUDIO_STARTING) {
      a->origin_ns = origin_ns;
      a->start_wall_ns = wall;
      a->phase = BP_AUDIO_PLAYING;
      pthread_cond_broadcast(&a->cv);
    }
    pthread_mutex_unlock(&a->mu);
    off += n;
  }
  return 0;
}

typedef struct {
  BpAudio *a;
  void *pa;
  int channels;
  int64_t *frames_written;
  int64_t origin_ns;
  double speed_eff;
  int aborted;
  int failed;
} EmitCtx;

static int audio_emit_cb(void *vctx, const int16_t *samples, int frames) {
  EmitCtx *c = (EmitCtx *)vctx;
  int er = audio_emit(c->a, c->pa, (const uint8_t *)samples, frames, c->channels,
                      c->frames_written, c->origin_ns, c->speed_eff);
  if (er == 1) {
    c->aborted = 1;
    return 1;
  }
  if (er < 0) {
    c->failed = 1;
    return -1;
  }
  return 0;
}

static void *audio_worker(void *arg) {
  (void)arg;
  BpAudio *a = &g_audio;
  char *path = NULL;
  int64_t req_start = 0;
  double target_speed = 1.0;
  int preserve_pitch = 1;
  int track_ordinal = -1;
  pthread_mutex_lock(&a->mu);
  if (a->path) path = strdup(a->path);
  req_start = a->start_ns;
  target_speed = a->speed_target;
  preserve_pitch = a->preserve_pitch;
  track_ordinal = a->track_ordinal;
  pthread_mutex_unlock(&a->mu);
  if (!path) {
    audio_fail(a, "out of memory");
    return NULL;
  }
  if (pulse_load() != 0) {
    free(path);
    audio_fail(a, "libpulse-simple.so.0 is not available");
    return NULL;
  }

  AVFormatContext *fmt = NULL;
  AVCodecContext *dec = NULL;
  AVPacket *pkt = NULL;
  AVFrame *frame = NULL;
  struct SwrContext *swr = NULL;
  uint8_t *outbuf = NULL;
  size_t outbuf_cap = 0;
  void *pa = NULL;
  int out_ch = 0, in_rate = 0, out_rate = 0;
  double speed_eff = 1.0;
  BpStretch *stretch = NULL;
  EmitCtx ectx;
  memset(&ectx, 0, sizeof(ectx));
  int64_t origin_ns = req_start;
  int have_origin = 0;
  int64_t frames_written = 0;
  int64_t last_pts_ns = req_start;
  int aborted = 0;

  fmt = avformat_alloc_context();
  if (!fmt) {
    audio_fail(a, "out of memory");
    goto done;
  }
  fmt->probesize = 262144;
  fmt->max_analyze_duration = 250000;
  AVDictionary *netopts = NULL;
  if (strstr(path, "://")) {
    av_dict_set(&netopts, "reconnect", "1", 0);
    av_dict_set(&netopts, "reconnect_streamed", "1", 0);
    av_dict_set(&netopts, "reconnect_delay_max", "2", 0);
    av_dict_set(&netopts, "rw_timeout", "15000000", 0);
  }
  int r = avformat_open_input(&fmt, path, NULL, &netopts);
  av_dict_free(&netopts);
  if (r < 0) {
    audio_fail(a, "open %s: %s", path, ff_err(r));
    goto done;
  }
  r = avformat_find_stream_info(fmt, NULL);
  if (r < 0) {
    audio_fail(a, "find_stream_info: %s", ff_err(r));
    goto done;
  }
  if (audio_is_aborted(a)) {
    aborted = 1;
    goto done;
  }
  int si = -1;
  if (track_ordinal >= 0) {
    int seen = 0;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
      if (fmt->streams[i]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
      if (seen == track_ordinal) {
        si = (int)i;
        break;
      }
      seen++;
    }
    if (si < 0) {
      audio_fail(a, "audio track %d not found", track_ordinal);
      goto done;
    }
  } else {
    si = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
  }
  if (si < 0) {
    audio_fail(a, "no audio stream");
    goto done;
  }
  AVStream *st = fmt->streams[si];
  const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
  if (!codec) {
    audio_fail(a, "no decoder for audio codec %s",
               avcodec_get_name(st->codecpar->codec_id));
    goto done;
  }
  dec = avcodec_alloc_context3(codec);
  if (!dec) {
    audio_fail(a, "out of memory");
    goto done;
  }
  r = avcodec_parameters_to_context(dec, st->codecpar);
  if (r < 0) {
    audio_fail(a, "audio parameters: %s", ff_err(r));
    goto done;
  }
  dec->pkt_timebase = st->time_base;
  r = avcodec_open2(dec, codec, NULL);
  if (r < 0) {
    audio_fail(a, "avcodec_open2(%s): %s", codec->name, ff_err(r));
    goto done;
  }
  int64_t offset_pts = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
  if (req_start > 0) {
    int64_t ts = offset_pts +
                 av_rescale_q(req_start, (AVRational){1, 1000000000}, st->time_base);
    if (av_seek_frame(fmt, si, ts, AVSEEK_FLAG_BACKWARD) >= 0) avcodec_flush_buffers(dec);
  }
  pkt = av_packet_alloc();
  frame = av_frame_alloc();
  if (!pkt || !frame) {
    audio_fail(a, "out of memory");
    goto done;
  }

  for (;;) {
    if (audio_is_aborted(a)) {
      aborted = 1;
      goto done;
    }
    r = avcodec_receive_frame(dec, frame);
    if (r == AVERROR(EAGAIN)) {
      int eof_sent = 0;
      for (;;) {
        int rr = av_read_frame(fmt, pkt);
        if (rr == AVERROR_EOF) {
          (void)avcodec_send_packet(dec, NULL);
          eof_sent = 1;
          break;
        }
        if (rr < 0) {
          audio_fail(a, "audio read: %s", ff_err(rr));
          goto done;
        }
        if (pkt->stream_index != si) {
          av_packet_unref(pkt);
          continue;
        }
        int sr = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (sr < 0 && sr != AVERROR(EAGAIN)) {
          audio_fail(a, "audio decode: %s", ff_err(sr));
          goto done;
        }
        break;
      }
      (void)eof_sent;
      continue;
    }
    if (r == AVERROR_EOF) break;
    if (r < 0) {
      audio_fail(a, "audio receive: %s", ff_err(r));
      goto done;
    }

    int frate = frame->sample_rate > 0 ? frame->sample_rate : dec->sample_rate;
    int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp
                                                                : frame->pts;
    int64_t pts_ns;
    if (ts != AV_NOPTS_VALUE)
      pts_ns = av_rescale_q(ts - offset_pts, st->time_base, (AVRational){1, 1000000000});
    else
      pts_ns = last_pts_ns;
    int64_t dur_ns = frate > 0 ? (int64_t)frame->nb_samples * 1000000000ll / frate : 0;
    last_pts_ns = pts_ns + dur_ns;
    if (frame->nb_samples <= 0 || frate <= 0) {
      av_frame_unref(frame);
      continue;
    }
    if (pts_ns + dur_ns <= req_start) {
      av_frame_unref(frame);
      continue;
    }
    int trim = 0;
    if (pts_ns < req_start) {
      int64_t delta = req_start - pts_ns;
      trim = (int)((delta * frate + 500000000ll) / 1000000000ll);
      if (trim < 0) trim = 0;
      if (trim > frame->nb_samples) trim = frame->nb_samples;
    }
    int nb = frame->nb_samples - trim;
    if (nb <= 0) {
      av_frame_unref(frame);
      continue;
    }

    if (!swr) {
      AVChannelLayout in_layout = frame->ch_layout;
      int in_alloc = 0;
      if (in_layout.order == AV_CHANNEL_ORDER_UNSPEC || in_layout.nb_channels <= 0) {
        int nch = in_layout.nb_channels > 0 ? in_layout.nb_channels
                                            : (dec->ch_layout.nb_channels > 0
                                                   ? dec->ch_layout.nb_channels
                                                   : 2);
        av_channel_layout_default(&in_layout, nch);
        in_alloc = 1;
      }
      AVChannelLayout out_layout = {0};
      if (in_layout.nb_channels > BP_AUDIO_MAX_CHANNELS ||
          av_channel_layout_copy(&out_layout, &in_layout) < 0) {
        av_channel_layout_uninit(&out_layout);
        av_channel_layout_default(&out_layout, 2); // downmix exotic layouts to stereo
      }
      out_ch = out_layout.nb_channels;
      in_rate = frate;
      if (preserve_pitch) {
        // Pitch-preserving path: resample to 48 kHz at the original pitch, then WSOLA
        // time-stretches the PCM stream (unless speed is exactly 1x).
        out_rate = BP_AUDIO_RATE;
        speed_eff = target_speed;
      } else {
        out_rate = (int)lrint((double)BP_AUDIO_RATE / target_speed);
        if (out_rate < 1000) out_rate = 1000;
        if (out_rate > 1000000) out_rate = 1000000;
        speed_eff = (double)BP_AUDIO_RATE / (double)out_rate;
      }
      r = swr_alloc_set_opts2(&swr, &out_layout, AV_SAMPLE_FMT_S16, out_rate, &in_layout,
                              (enum AVSampleFormat)frame->format, in_rate, 0, NULL);
      av_channel_layout_uninit(&out_layout);
      if (in_alloc) av_channel_layout_uninit(&in_layout);
      if (r < 0 || !swr || swr_init(swr) < 0) {
        audio_fail(a, "resampler init failed");
        goto done;
      }
      pthread_mutex_lock(&a->mu);
      a->speed = speed_eff;
      pthread_mutex_unlock(&a->mu);
      if (preserve_pitch && fabs(target_speed - 1.0) > 0.0005) {
        stretch = bp_stretch_new(out_ch, target_speed);
        if (!stretch) {
          audio_fail(a, "time-stretch init failed");
          goto done;
        }
      }
      ectx.a = a;
      ectx.pa = NULL;
      ectx.channels = out_ch;
      ectx.frames_written = &frames_written;
      ectx.origin_ns = req_start;
      ectx.speed_eff = speed_eff;
      ectx.aborted = 0;
      ectx.failed = 0;

      PaSampleSpec ss;
      memset(&ss, 0, sizeof(ss));
      ss.format = 3; // PA_SAMPLE_S16LE
      ss.rate = BP_AUDIO_RATE;
      ss.channels = (uint8_t)out_ch;
      double bps = (double)BP_AUDIO_RATE * (double)out_ch * 2.0;
      PaBufferAttr attr;
      attr.maxlength = (uint32_t)(bps * 0.20);
      attr.tlength = (uint32_t)(bps * 0.05);
      attr.prebuf = 0;
      attr.minreq = (uint32_t)(bps * 0.02);
      attr.fragsize = (uint32_t)-1;
      int perr = 0;
      const char *sink = getenv("BLOODPLAYER_AUDIO_SINK");
      if (sink && !sink[0]) sink = NULL;
      pa = g_pulse.open_stream(NULL, "bloodplayer", 1 /* PA_STREAM_PLAYBACK */, sink,
                               "playback", &ss, NULL, &attr, &perr);
      if (!pa) {
        audio_fail(a, "PulseAudio connect failed (%d)", perr);
        goto done;
      }
      ectx.pa = pa;
    }

    const uint8_t *in_ptr[BP_AUDIO_MAX_CHANNELS];
    memset(in_ptr, 0, sizeof(in_ptr));
    if (trim > 0) {
      int planar = av_sample_fmt_is_planar((enum AVSampleFormat)frame->format);
      int bps = av_get_bytes_per_sample((enum AVSampleFormat)frame->format);
      if (bps <= 0) bps = 4;
      int planes = planar ? out_ch : 1;
      for (int c = 0; c < planes; c++) {
        in_ptr[c] = frame->extended_data[c] +
                    (size_t)trim * (size_t)bps * (planar ? 1u : (size_t)out_ch);
      }
    } else {
      int planes = av_sample_fmt_is_planar((enum AVSampleFormat)frame->format) ? out_ch : 1;
      for (int c = 0; c < planes && c < BP_AUDIO_MAX_CHANNELS; c++)
        in_ptr[c] = frame->extended_data[c];
    }
    int64_t delay = swr_get_delay(swr, in_rate);
    int max_out = (int)av_rescale_rnd(delay + nb, out_rate, in_rate, AV_ROUND_UP) + 64;
    size_t need = (size_t)max_out * (size_t)out_ch * sizeof(int16_t);
    if (need > outbuf_cap) {
      size_t newcap = outbuf_cap ? outbuf_cap : 8192;
      while (newcap < need) newcap = newcap + newcap / 2 + 1024;
      uint8_t *nbuf = av_realloc(outbuf, newcap);
      if (!nbuf) {
        audio_fail(a, "out of memory");
        goto done;
      }
      outbuf = nbuf;
      outbuf_cap = newcap;
    }
    int got = swr_convert(swr, &outbuf, max_out, in_ptr, nb);
    if (got < 0) {
      audio_fail(a, "resample: %s", ff_err(got));
      goto done;
    }
    if (!have_origin) {
      origin_ns = pts_ns + (int64_t)trim * 1000000000ll / frate;
      if (origin_ns < 0) origin_ns = 0;
      have_origin = 1;
    }
    if (got > 0) {
      if (stretch) {
        ectx.origin_ns = origin_ns;
        int er = bp_stretch_push(stretch, (const int16_t *)outbuf, got, audio_emit_cb, &ectx);
        if (er != 0) {
          aborted = er > 0 || ectx.aborted;
          goto done;
        }
      } else {
        int er = audio_emit(a, pa, outbuf, got, out_ch, &frames_written, origin_ns, speed_eff);
        if (er != 0) {
          aborted = er > 0;
          goto done;
        }
      }
    }
    av_frame_unref(frame);
  }

  // Flush samples still buffered inside the resampler.
  if (swr) {
    for (;;) {
      if (audio_is_aborted(a)) {
        aborted = 1;
        goto done;
      }
      int max_out =
          (int)av_rescale_rnd(swr_get_delay(swr, in_rate), out_rate, in_rate, AV_ROUND_UP) + 64;
      size_t need = (size_t)max_out * (size_t)out_ch * sizeof(int16_t);
      if (need > outbuf_cap) {
        size_t newcap = outbuf_cap ? outbuf_cap : 8192;
        while (newcap < need) newcap = newcap + newcap / 2 + 1024;
        uint8_t *nbuf = av_realloc(outbuf, newcap);
        if (!nbuf) {
          audio_fail(a, "out of memory");
          goto done;
        }
        outbuf = nbuf;
        outbuf_cap = newcap;
      }
      int got = swr_convert(swr, &outbuf, max_out, NULL, 0);
      if (got < 0) {
        audio_fail(a, "resample flush: %s", ff_err(got));
        goto done;
      }
      if (got == 0) break;
      if (stretch) {
        ectx.origin_ns = origin_ns;
        int er = bp_stretch_push(stretch, (const int16_t *)outbuf, got, audio_emit_cb, &ectx);
        if (er != 0) {
          aborted = er > 0 || ectx.aborted;
          goto done;
        }
      } else {
        int er = audio_emit(a, pa, outbuf, got, out_ch, &frames_written, origin_ns, speed_eff);
        if (er != 0) {
          aborted = er > 0;
          goto done;
        }
      }
    }
    if (stretch) {
      ectx.origin_ns = origin_ns;
      int er = bp_stretch_flush(stretch, audio_emit_cb, &ectx);
      if (er != 0) {
        aborted = er > 0 || ectx.aborted;
        goto done;
      }
    }
  }

  if (!pa) {
    // Start position is at/after the end of the audio stream: no samples to play, but the
    // audio clock can still carry video forward from here.
    pthread_mutex_lock(&a->mu);
    a->end_media_ns = req_start;
    a->ended_wall_ns = bp_mono_ns();
    if (a->phase == BP_AUDIO_STARTING) {
      a->phase = BP_AUDIO_ENDED;
      pthread_cond_broadcast(&a->cv);
    }
    pthread_mutex_unlock(&a->mu);
    goto done;
  }

  int derr = 0;
  if (g_pulse.drain(pa, &derr) < 0) {
    if (!audio_is_aborted(a)) audio_fail(a, "PulseAudio drain failed (%d)", derr);
    goto done;
  }
  uint64_t now = bp_mono_ns();
  pthread_mutex_lock(&a->mu);
  a->end_media_ns =
      origin_ns + (int64_t)((double)frames_written * speed_eff * 1e9 / (double)BP_AUDIO_RATE);
  a->ended_wall_ns = now;
  if (!a->abort) a->phase = BP_AUDIO_ENDED;
  pthread_cond_broadcast(&a->cv);
  pthread_mutex_unlock(&a->mu);

done:
  if (pa) g_pulse.free_stream(pa);
  if (stretch) bp_stretch_free(stretch);
  if (swr) swr_free(&swr);
  av_free(outbuf);
  if (frame) av_frame_free(&frame);
  if (pkt) av_packet_free(&pkt);
  if (dec) avcodec_free_context(&dec);
  if (fmt) avformat_close_input(&fmt);
  free(path);
  (void)aborted;
  return NULL;
}

// Stop and join any running audio worker. Never call while holding g_audio.mu.
static void audio_stop_any(void) {
  pthread_mutex_lock(&g_audio.mu);
  g_audio.abort = 1;
  int join = g_audio.thread_valid;
  g_audio.thread_valid = 0;
  pthread_t th = g_audio.thread;
  pthread_mutex_unlock(&g_audio.mu);
  if (join) pthread_join(th, NULL);
  pthread_mutex_lock(&g_audio.mu);
  free(g_audio.path);
  g_audio.path = NULL;
  g_audio.handle = 0;
  g_audio.phase = BP_AUDIO_IDLE;
  g_audio.err[0] = '\0';
  g_audio.abort = 0;
  g_audio.last_pos_ns = 0;
  g_audio.last_pos_wall_ns = 0;
  g_audio.origin_ns = 0;
  g_audio.start_wall_ns = 0;
  g_audio.end_media_ns = 0;
  g_audio.ended_wall_ns = 0;
  pthread_mutex_unlock(&g_audio.mu);
}

// --- exported host API ----------------------------------------------------------------

static uint64_t audio_start_common(uint64_t handle, int track_ordinal, int64_t start_ns,
                                   uint64_t speed_milli, uint64_t volume_milli,
                                   int preserve_pitch) {
  bp_clear_error();
  const char *mpath = bp_media_path(handle);
  if (!mpath) {
    bp_set_error("audio: invalid media handle");
    return 1;
  }
  char *dup = strdup(mpath);
  if (!dup) {
    bp_set_error("audio: out of memory");
    return 1;
  }
  if (start_ns < 0) start_ns = 0;
  if (speed_milli < 50) speed_milli = 50;
  if (speed_milli > 32000) speed_milli = 32000;
  if (volume_milli > 2000) volume_milli = 2000;
  if (track_ordinal < 0) track_ordinal = -1;
  audio_stop_any();
  pthread_mutex_lock(&g_audio.mu);
  g_audio.handle = handle;
  g_audio.path = dup;
  g_audio.start_ns = start_ns;
  g_audio.speed_target = (double)speed_milli / 1000.0;
  g_audio.speed = 1.0;
  g_audio.volume_milli = (int)volume_milli;
  g_audio.track_ordinal = track_ordinal;
  g_audio.preserve_pitch = preserve_pitch ? 1 : 0;
  g_audio.abort = 0;
  g_audio.err[0] = '\0';
  g_audio.phase = BP_AUDIO_STARTING;
  g_audio.last_pos_ns = start_ns;
  g_audio.last_pos_wall_ns = bp_mono_ns();
  g_audio.origin_ns = start_ns;
  g_audio.start_wall_ns = 0;
  g_audio.end_media_ns = start_ns;
  g_audio.ended_wall_ns = 0;
  int cr = pthread_create(&g_audio.thread, NULL, audio_worker, NULL);
  if (cr != 0) {
    g_audio.phase = BP_AUDIO_FAILED;
    snprintf(g_audio.err, sizeof(g_audio.err), "cannot create audio thread (%d)", cr);
    g_audio.thread_valid = 0;
  } else {
    g_audio.thread_valid = 1;
  }
  // Wait for the worker to open the device and publish the first PCM chunk (or fail).
  struct timespec deadline;
  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += 3;
  int timed_out = 0;
  while (g_audio.phase == BP_AUDIO_STARTING && !timed_out) {
    int wr = pthread_cond_timedwait(&g_audio.cv, &g_audio.mu, &deadline);
    if (wr == ETIMEDOUT) timed_out = 1;
  }
  int ph = g_audio.phase;
  char err[256];
  snprintf(err, sizeof(err), "%s", g_audio.err);
  if (timed_out && ph == BP_AUDIO_STARTING) {
    g_audio.abort = 1;
    snprintf(err, sizeof(err), "audio start timed out");
    ph = BP_AUDIO_FAILED;
  }
  pthread_mutex_unlock(&g_audio.mu);
  if (ph == BP_AUDIO_PLAYING || ph == BP_AUDIO_ENDED) return 0;
  bp_set_error("audio: %s", err[0] ? err : "start failed");
  return 1;
}

BP_EXPORT uint64_t bloodplayer_audio_start(uint64_t handle, int64_t start_ns,
                                           uint64_t speed_milli, uint64_t volume_milli) {
  return audio_start_common(handle, -1, start_ns, speed_milli, volume_milli, 1);
}

// Track-selecting + pitch-preserving variant: `track_ordinal` is the 0-based audio track
// (use a huge value / UINT64_MAX for best); preserve_pitch=1 uses WSOLA time-stretch.
BP_EXPORT uint64_t bloodplayer_audio_start_ex(uint64_t handle, uint64_t track_ordinal,
                                              int64_t start_ns, uint64_t speed_milli,
                                              uint64_t volume_milli, uint64_t preserve_pitch) {
  int ord = track_ordinal > 1000000u ? -1 : (int)track_ordinal;
  return audio_start_common(handle, ord, start_ns, speed_milli, volume_milli,
                            preserve_pitch != 0);
}

BP_EXPORT uint64_t bloodplayer_audio_stop(uint64_t handle) {
  pthread_mutex_lock(&g_audio.mu);
  int match = (handle == 0) || (g_audio.handle == handle && g_audio.phase != BP_AUDIO_IDLE);
  pthread_mutex_unlock(&g_audio.mu);
  if (match) audio_stop_any();
  return 0;
}

BP_EXPORT int64_t bloodplayer_audio_position_ns(uint64_t handle) {
  uint64_t now = bp_mono_ns();
  pthread_mutex_lock(&g_audio.mu);
  int64_t pos = -1;
  if (g_audio.handle == handle) pos = audio_position_locked(now);
  pthread_mutex_unlock(&g_audio.mu);
  return pos;
}

BP_EXPORT uint64_t bloodplayer_audio_active(uint64_t handle) {
  pthread_mutex_lock(&g_audio.mu);
  uint64_t active =
      (g_audio.handle == handle &&
       (g_audio.phase == BP_AUDIO_PLAYING || g_audio.phase == BP_AUDIO_ENDED))
          ? 1
          : 0;
  pthread_mutex_unlock(&g_audio.mu);
  return active;
}

BP_EXPORT uint64_t bloodplayer_audio_set_volume(uint64_t handle, uint64_t volume_milli) {
  if (volume_milli > 2000) volume_milli = 2000;
  pthread_mutex_lock(&g_audio.mu);
  if (g_audio.handle == handle || g_audio.handle == 0)
    g_audio.volume_milli = (int)volume_milli;
  pthread_mutex_unlock(&g_audio.mu);
  return 0;
}

void bp_audio_stop_for_media(uint64_t handle) {
  if (handle) (void)bloodplayer_audio_stop(handle);
}
