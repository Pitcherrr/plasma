// FFmpeg-backed media host: probing, fast first-frame decode, seeking, PNG dumps, rendering
// the current frame into a presentation buffer. Video and still images share one path.
#include "bp_internal.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <unistd.h>
#include <libswscale/swscale.h>
#include <pthread.h>
#include <stdarg.h>

#define BP_MAX_MEDIA 16
#define BP_MAX_CHAPTERS 64

// Media open flags.
#define BP_THREAD_MASK 3u
#define BP_OPEN_SLOW 4u
#define BP_OPEN_FULL_INFO 16u
#define BP_OPEN_ZEROCOPY 128u
#define BP_HW_SHIFT 5u
#define BP_HW_MASK 3u
#define BP_HW_NONE 0u
#define BP_HW_VAAPI 1u
#define BP_HW_AUTO 2u
#define BP_HW_NVDEC 3u

// Zoom modes for rendering.
#define BP_ZOOM_FIT 0
#define BP_ZOOM_ACTUAL 1
#define BP_ZOOM_FILL 2

typedef struct {
  bool used;
  bool opening; // a prefetch thread owns the slot until join
  uint64_t id;
  char *path;
  char errmsg[256];
  pthread_t thread;
  int thread_result;
  int64_t prefetch_start_ns;
  uint64_t open_flags;
  bool opened;
  uint64_t opened_us;

  int kind; // 0 = timed video, 1 = still image
  AVFormatContext *fmt;
  AVCodecContext *dec;
  AVBufferRef *hw_device;
  int hw_active; // 1 when decoding through a VAAPI or CUDA/NVDEC device
  int hw_backend; // 0 software, 1 VAAPI, 2 NVDEC/CUDA
  int zero_copy;  // keep VAAPI frames on the GPU for zero-copy dmabuf presentation
  int hybrid;     // auto mode: first frame single-threaded, switch before playback frame 2
  int want_switch;
  int switched;
  int just_switched;
  AVFrame *decoded;
  AVFrame *hw_pool[4]; // reusable software download buffers for VAAPI frames
  int stream_idx;
  AVRational tb;
  AVRational fps;
  int64_t offset_pts;
  int64_t duration_ns;
  int width, height;
  int has_audio;
  int audio_streams[32];
  int audio_count;
  int sub_streams[32];
  int sub_count;
  int chapter_count;
  struct {
    int64_t start_ns;
    int64_t end_ns;
    char title[128];
  } chapters[BP_MAX_CHAPTERS];
  int recover_attempts;
  int recoveries;
  int in_recover;
  int codec_id;
  int pix_fmt;
  int64_t bit_rate;
  int64_t n_frames;
  int rotation;

  int has_frame;
  int has_pending;
  int started;
  int flushed;
  AVFrame *cur;
  AVFrame *pending;
  AVFrame *raw;
  AVPacket *pkt;
  int64_t cur_pts_ns;
  int64_t pending_pts_ns;
  int64_t cur_index;
  uint64_t frames_decoded;
  uint64_t last_decode_us;

  struct SwsContext *sws;
  int sws_src_w, sws_src_h, sws_src_fmt, sws_dst_w, sws_dst_h;
} BpMedia;

static BpMedia g_slots[BP_MAX_MEDIA];
static uint64_t g_next_id = 0;

static void media_error(BpMedia *m, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(m->errmsg, sizeof(m->errmsg), fmt, ap);
  va_end(ap);
  bp_set_error("%s", m->errmsg);
}

static const char *ff_err(int errnum) {
  static _Thread_local char buf[128];
  av_strerror(errnum, buf, sizeof(buf));
  return buf;
}

static bool name_is_still(const char *name) {
  if (!name) return false;
  if (strcmp(name, "image2") == 0) return true;
  size_t n = strlen(name);
  return n > 5 && strcmp(name + n - 5, "_pipe") == 0;
}

static bool path_is_url(const char *path) {
  return path && strstr(path, "://") != NULL;
}

// Network safety: reconnect dropped HTTP/HLS streams and bound blocking I/O so a dead server
// cannot hang the player forever. Local files are opened with plain defaults.
static void apply_open_options(AVDictionary **opts, const char *path) {
  if (!path_is_url(path) || !opts) return;
  av_dict_set(opts, "reconnect", "1", 0);
  av_dict_set(opts, "reconnect_streamed", "1", 0);
  av_dict_set(opts, "reconnect_delay_max", "2", 0);
  av_dict_set(opts, "rw_timeout", "15000000", 0);
}

// Pick the main video stream, ignoring attached cover-art pictures (MP3/FLAC album art) so
// an audio file with embedded art still plays as audio-only instead of a one-frame video.
static int find_video_stream(AVFormatContext *fmt) {
  int si = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
  if (si >= 0 && si < (int)fmt->nb_streams &&
      (fmt->streams[si]->disposition & AV_DISPOSITION_ATTACHED_PIC))
    si = -1;
  if (si < 0) {
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
      AVStream *st = fmt->streams[i];
      if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
          !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) && st->codecpar->width > 0) {
        si = (int)i;
        break;
      }
    }
  }
  return si;
}

static int effective_pix_fmt(const AVFrame *f) {
  if ((f->format == AV_PIX_FMT_VAAPI || f->format == AV_PIX_FMT_CUDA) && f->hw_frames_ctx) {
    return ((AVHWFramesContext *)f->hw_frames_ctx->data)->sw_format;
  }
  return f->format;
}

static int64_t pts_to_ns(const BpMedia *m, int64_t pts) {
  if (pts == AV_NOPTS_VALUE) return m->cur_pts_ns;
  int64_t rel = pts - m->offset_pts;
  return av_rescale_q(rel, m->tb, (AVRational){1, 1000000000});
}

static int64_t pts_to_index(const BpMedia *m, int64_t pts_ns) {
  if (m->fps.num <= 0 || m->fps.den <= 0 || pts_ns < 0) return 0;
  __int128 num = (__int128)pts_ns * m->fps.num;
  __int128 den = (__int128)m->fps.den * 1000000000;
  return (int64_t)((num + den / 2) / den);
}

static BpMedia *lookup(uint64_t id) {
  if (!id) return NULL;
  for (int i = 0; i < BP_MAX_MEDIA; i++) {
    BpMedia *m = &g_slots[i];
    if (m->used && m->id == id && !m->opening) return m;
  }
  return NULL;
}

static void media_free(BpMedia *m) {
  if (m->id) bp_audio_stop_for_media(m->id);
  if (m->sws) sws_freeContext(m->sws);
  if (m->hw_device) av_buffer_unref(&m->hw_device);
  if (m->decoded) av_frame_free(&m->decoded);
  for (int i = 0; i < 4; i++) {
    if (m->hw_pool[i]) av_frame_free(&m->hw_pool[i]);
  }
  if (m->raw) av_frame_free(&m->raw);
  if (m->cur) av_frame_free(&m->cur);
  if (m->pending) av_frame_free(&m->pending);
  if (m->pkt) av_packet_free(&m->pkt);
  if (m->dec) avcodec_free_context(&m->dec);
  if (m->fmt) avformat_close_input(&m->fmt);
  free(m->path);
  *m = (BpMedia){0};
}

static int reopen_stream(BpMedia *m);
static int recover_stream(BpMedia *m);
static int fallback_to_software(BpMedia *m);
static int switch_to_frame_threads(BpMedia *m);
static int env_frame_threads(void);

// Pick (or allocate) a reusable software NV12/P010 frame for a VAAPI download. Reusing the
// destination avoids per-frame buffer allocation and keeps the VAAPI copy on its fast path
// (~6 ms vs ~11-30 ms for 4K frames with fresh allocations).
static AVFrame *hw_pool_frame(BpMedia *m, int width, int height, enum AVPixelFormat sw_fmt) {
  for (int i = 0; i < 4; i++) {
    AVFrame *f = m->hw_pool[i];
    if (f && f->buf[0] && f->width == width && f->height == height && f->format == sw_fmt &&
        av_frame_is_writable(f)) {
      return f;
    }
  }
  for (int i = 0; i < 4; i++) {
    if (!m->hw_pool[i]) m->hw_pool[i] = av_frame_alloc();
    AVFrame *f = m->hw_pool[i];
    if (!f) return NULL;
    if (f->buf[0] && !av_frame_is_writable(f)) continue; // still referenced by cur/pending
    av_frame_unref(f);
    f->format = sw_fmt;
    f->width = width;
    f->height = height;
    if (av_frame_get_buffer(f, 0) < 0) return NULL;
    return f;
  }
  return NULL;
}

// Decode the next frame from the decoder into m->raw. Returns 0 frame, 1 eof, -1 error.
static int decode_raw(BpMedia *m, int64_t *pts_ns, uint64_t *decode_us) {
  uint64_t t0 = bp_mono_ns();
  for (;;) {
    int r = avcodec_receive_frame(m->dec, m->decoded);
    if (r == 0) {
      int hw_frame = m->hw_active && (m->decoded->format == AV_PIX_FMT_VAAPI ||
                                      m->decoded->format == AV_PIX_FMT_CUDA);
      if (hw_frame && m->zero_copy && m->decoded->hw_frames_ctx &&
          ((AVHWFramesContext *)m->decoded->hw_frames_ctx->data)->sw_format == AV_PIX_FMT_NV12) {
        // Zero-copy path: keep the hardware frame; the GPU presenter imports it through
        // DRM_PRIME (VAAPI) or CUDA-GL interop (NVDEC) without touching system memory.
        av_frame_unref(m->raw);
        av_frame_move_ref(m->raw, m->decoded);
      } else if (hw_frame) {
        // Hardware frame: download to system memory (NV12) once; all downstream scaling,
        // PNG export and state handling stay on ordinary software AVFrames.
        uint64_t tt = bp_mono_ns();
        enum AVPixelFormat sw_fmt = AV_PIX_FMT_NV12;
        enum AVPixelFormat *fmts = NULL;
        if (m->decoded->hw_frames_ctx &&
            av_hwframe_transfer_get_formats(m->decoded->hw_frames_ctx,
                                            AV_HWFRAME_TRANSFER_DIRECTION_FROM, &fmts, 0) == 0 &&
            fmts && fmts[0] != AV_PIX_FMT_NONE) {
          sw_fmt = fmts[0];
        }
        AVFrame *dst = hw_pool_frame(m, m->decoded->width, m->decoded->height, sw_fmt);
        av_frame_unref(m->raw);
        int tr;
        if (dst) {
          tr = av_hwframe_transfer_data(dst, m->decoded, 0);
          if (tr >= 0) {
            if (av_frame_ref(m->raw, dst) < 0) tr = AVERROR(ENOMEM);
          }
        } else {
          tr = av_hwframe_transfer_data(m->raw, m->decoded, 0);
        }
        if (tr < 0) {
          media_error(m, "av_hwframe_transfer_data: %s", ff_err(tr));
          return -1;
        }
        uint64_t hw_us = (bp_mono_ns() - tt) / 1000;
        if (getenv("BLOODPLAYER_HW_DEBUG")) {
          fprintf(stderr, "hw frame %dx%d fmt=%d transfer_us=%llu pool=%d\n", m->decoded->width,
                  m->decoded->height, m->decoded->format, (unsigned long long)hw_us, dst != NULL);
        }
        m->raw->pts = m->decoded->pts;
        m->raw->best_effort_timestamp = m->decoded->best_effort_timestamp;
      } else {
        av_frame_unref(m->raw);
        av_frame_move_ref(m->raw, m->decoded);
      }
      *pts_ns = pts_to_ns(m, m->raw->best_effort_timestamp != AV_NOPTS_VALUE
                                 ? m->raw->best_effort_timestamp
                                 : m->raw->pts);
      m->frames_decoded++;
      m->recover_attempts = 0;
      uint64_t us = (bp_mono_ns() - t0) / 1000;
      m->last_decode_us = us;
      if (decode_us) *decode_us = us;
      return 0;
    }
    if (r == AVERROR_EOF) return 1;
    if (r != AVERROR(EAGAIN)) {
      media_error(m, "avcodec_receive_frame: %s", ff_err(r));
      return -1;
    }
    if (m->flushed) return 1;
    for (;;) {
      int rr = av_read_frame(m->fmt, m->pkt);
      if (rr == AVERROR_EOF) {
        int sr = avcodec_send_packet(m->dec, NULL);
        if (sr < 0 && sr != AVERROR_EOF) {
          media_error(m, "avcodec_send_packet(flush): %s", ff_err(sr));
          return -1;
        }
        m->flushed = 1;
        break;
      }
      if (rr < 0) {
        // Mid-stream read failure (dropped network connection or damaged container):
        // try to reopen and resume at the last displayed position before giving up.
        if (!m->in_recover && m->recover_attempts < 4 && m->opened && m->path &&
            recover_stream(m) == 0) {
          m->recover_attempts++;
          if (m->has_pending) {
            // Deliver the resumption frame from the recovered stream immediately.
            av_frame_unref(m->raw);
            av_frame_move_ref(m->raw, m->pending);
            m->has_pending = 0;
            *pts_ns = m->pending_pts_ns;
            m->frames_decoded++;
            m->recover_attempts = 0;
            uint64_t us = (bp_mono_ns() - t0) / 1000;
            m->last_decode_us = us;
            if (decode_us) *decode_us = us;
            return 0;
          }
          break;
        }
        media_error(m, "av_read_frame: %s", ff_err(rr));
        return -1;
      }
      if (m->pkt->stream_index != m->stream_idx) {
        av_packet_unref(m->pkt);
        continue;
      }
      int sr = avcodec_send_packet(m->dec, m->pkt);
      av_packet_unref(m->pkt);
      if (sr < 0 && sr != AVERROR(EAGAIN)) {
        media_error(m, "avcodec_send_packet: %s", ff_err(sr));
        return -1;
      }
      break;
    }
  }
}

// Advance to the next display frame (after any pending lookahead). 0 frame, 1 eof, -1 error.
static int media_next_impl(BpMedia *m, int64_t *pts_ns, uint64_t *decode_us) {
  if (m->has_pending) {
    av_frame_unref(m->cur);
    av_frame_move_ref(m->cur, m->pending);
    m->has_pending = 0;
    m->has_frame = 1;
    m->pix_fmt = effective_pix_fmt(m->cur);
    m->cur_pts_ns = m->pending_pts_ns;
    m->cur_index = pts_to_index(m, m->cur_pts_ns);
    if (pts_ns) *pts_ns = m->cur_pts_ns;
    if (decode_us) *decode_us = 0;
    return 0;
  }
  if (m->hybrid && m->want_switch && m->has_frame) {
    // Auto mode: frame 0 was decoded single-threaded for TTFF; switch to frame-threaded
    // decoding for subsequent playback frames so high speeds (2x-4x, 120-240 fps) stay smooth.
    (void)switch_to_frame_threads(m);
    if (m->has_pending) {
      av_frame_unref(m->cur);
      av_frame_move_ref(m->cur, m->pending);
      m->has_pending = 0;
      m->has_frame = 1;
      m->pix_fmt = effective_pix_fmt(m->cur);
      m->cur_pts_ns = m->pending_pts_ns;
      m->cur_index = pts_to_index(m, m->cur_pts_ns);
      if (pts_ns) *pts_ns = m->cur_pts_ns;
      if (decode_us) *decode_us = 0;
      return 0;
    }
  }
  int64_t pts = 0;
  uint64_t us = 0;
  int r = decode_raw(m, &pts, &us);
  if (r != 0) return r;
  av_frame_unref(m->cur);
  av_frame_move_ref(m->cur, m->raw);
  m->has_frame = 1;
  m->pix_fmt = effective_pix_fmt(m->cur);
  m->cur_pts_ns = pts;
  m->cur_index = pts_to_index(m, pts);
  m->started = 1;
  if (pts_ns) *pts_ns = pts;
  if (decode_us) *decode_us = us;
  return 0;
}

// Show the frame at t_ns (the latest frame whose pts <= t_ns; the first frame if t_ns is
// before it). 0 frame, 1 no frame, -1 error.
static int media_seek_impl(BpMedia *m, int64_t t_ns, int64_t *pts_ns, uint64_t *decode_us) {
  uint64_t t0 = bp_mono_ns();
  if (t_ns < 0) t_ns = 0;
  if (m->kind == 2) {
    if (m->duration_ns > 0 && t_ns > m->duration_ns) t_ns = m->duration_ns;
    m->cur_pts_ns = t_ns;
    if (pts_ns) *pts_ns = t_ns;
    if (decode_us) *decode_us = 0;
    return 0;
  }
  if (m->kind == 1) {
    // Still images have no timeline: the frame is always the one decoded frame.
    if (m->has_frame) {
      if (pts_ns) *pts_ns = m->cur_pts_ns;
      if (decode_us) *decode_us = 0;
      return 0;
    }
    int r = media_next_impl(m, pts_ns, decode_us);
    return r == 1 ? 1 : r;
  }
  if (!m->started && t_ns == 0) {
    // Nothing has been read yet and the target is the start: no seek needed.
    int r = media_next_impl(m, pts_ns, decode_us);
    return r == 1 ? 1 : r;
  }
  // Always seek to the preceding keyframe (even in a freshly opened stream) so far-apart
  // targets do not decode from the beginning of the file.
  int64_t ts = m->offset_pts + av_rescale_q(t_ns, (AVRational){1, 1000000000}, m->tb);
  int sr = av_seek_frame(m->fmt, m->stream_idx, ts, AVSEEK_FLAG_BACKWARD);
  if (sr < 0) {
    // Containers without seeking (e.g. GIF) restart from the beginning and decode forward.
    // Reopen even on a fresh stream: a failed seek can leave the demuxer at EOF.
    if (reopen_stream(m) != 0) return -1;
  } else {
    avcodec_flush_buffers(m->dec);
    m->flushed = 0;
    m->has_pending = 0;
  }
  m->started = 1;
  const int64_t tol = 500; // ns
  int found = 0;
  bool retried = false;
  for (;;) {
    int64_t pts = 0;
    int r = decode_raw(m, &pts, NULL);
    if (r < 0 && m->hw_active && !retried) {
      retried = true;
      if (fallback_to_software(m) != 0) return -1;
      m->started = 0;
      return media_seek_impl(m, t_ns, pts_ns, decode_us);
    }
    if (r < 0) return -1;
    if (r == 1) {
      if (found) break;
      return 1;
    }
    if (pts <= t_ns + tol) {
      av_frame_unref(m->cur);
      av_frame_move_ref(m->cur, m->raw);
      m->has_frame = 1;
      m->pix_fmt = effective_pix_fmt(m->cur);
      m->cur_pts_ns = pts;
      m->cur_index = pts_to_index(m, pts);
      found = 1;
      continue;
    }
    // pts > t_ns
    if (!found) {
      // Target lies before the first frame: show the first frame.
      av_frame_unref(m->cur);
      av_frame_move_ref(m->cur, m->raw);
      m->has_frame = 1;
      m->pix_fmt = effective_pix_fmt(m->cur);
      m->cur_pts_ns = pts;
      m->cur_index = pts_to_index(m, pts);
      found = 1;
      break;
    }
    av_frame_unref(m->pending);
    av_frame_move_ref(m->pending, m->raw);
    m->has_pending = 1;
    m->pending_pts_ns = pts;
    break;
  }
  if (pts_ns) *pts_ns = m->cur_pts_ns;
  if (decode_us) *decode_us = (bp_mono_ns() - t0) / 1000;
  return 0;
}

// --- hardware decoding (VAAPI / NVIDIA NVDEC through CUDA) ----------------------------

static enum AVPixelFormat get_vaapi_format(struct AVCodecContext *s,
                                           const enum AVPixelFormat *pix_fmts) {
  (void)s;
  for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
    if (*p == AV_PIX_FMT_VAAPI) return *p;
  }
  return AV_PIX_FMT_NONE;
}

static enum AVPixelFormat get_cuda_format(struct AVCodecContext *s,
                                          const enum AVPixelFormat *pix_fmts) {
  (void)s;
  for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
    if (*p == AV_PIX_FMT_CUDA) return *p;
  }
  return AV_PIX_FMT_NONE;
}

static bool codec_supports_hw(const AVCodec *codec, enum AVHWDeviceType type) {
  for (int i = 0;; i++) {
    const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
    if (!cfg) break;
    if (cfg->device_type == type && (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
      return true;
  }
  return false;
}

static bool codec_supports_vaapi(const AVCodec *codec) {
  return codec_supports_hw(codec, AV_HWDEVICE_TYPE_VAAPI);
}

static bool codec_supports_cuda(const AVCodec *codec) {
  return codec_supports_hw(codec, AV_HWDEVICE_TYPE_CUDA);
}

// Find the GPU driving a connected display connector via sysfs and map its vendor to the
// platform hardware-decode API: NVIDIA -> NVDEC, AMD/Intel -> VAAPI (with its render node).
static int detect_display_hw(char *vaapi_node, size_t cap) {
  if (vaapi_node && cap) vaapi_node[0] = '\0';
  DIR *dir = opendir("/sys/class/drm");
  if (!dir) return 0;
  char chosen_card[32] = "";
  struct dirent *de;
  while ((de = readdir(dir)) != NULL) {
    const char *name = de->d_name;
    if (strncmp(name, "card", 4) != 0) continue;
    const char *dash = strchr(name, '-');
    if (!dash) continue;
    char status_path[PATH_MAX];
    snprintf(status_path, sizeof(status_path), "/sys/class/drm/%s/status", name);
    FILE *f = fopen(status_path, "r");
    if (!f) continue;
    char line[64] = "";
    if (!fgets(line, sizeof(line), f)) {
      fclose(f);
      continue;
    }
    fclose(f);
    if (strncmp(line, "connected", 9) != 0) continue;
    size_t card_len = (size_t)(dash - name);
    if (card_len >= sizeof(chosen_card)) continue;
    memcpy(chosen_card, name, card_len);
    chosen_card[card_len] = '\0';
    break;
  }
  closedir(dir);
  if (!chosen_card[0]) {
    // No connected connector info: fall back to the first DRM card's driver.
    DIR *d2 = opendir("/sys/class/drm");
    if (d2) {
      struct dirent *e;
      while ((e = readdir(d2)) != NULL) {
        if (strncmp(e->d_name, "card", 4) == 0 && !strchr(e->d_name, '-')) {
          snprintf(chosen_card, sizeof(chosen_card), "%s", e->d_name);
          break;
        }
      }
      closedir(d2);
    }
  }
  if (!chosen_card[0]) return 0;
  char uevent[PATH_MAX], driver[64] = "";
  snprintf(uevent, sizeof(uevent), "/sys/class/drm/%s/device/uevent", chosen_card);
  FILE *uf = fopen(uevent, "r");
  if (uf) {
    char line[256];
    while (fgets(line, sizeof(line), uf)) {
      if (strncmp(line, "DRIVER=", 7) == 0) {
        snprintf(driver, sizeof(driver), "%s", line + 7);
        char *nl = strchr(driver, '\n');
        if (nl) *nl = '\0';
        break;
      }
    }
    fclose(uf);
  }
  if (strcmp(driver, "nvidia") == 0) return 2;
  if (strcmp(driver, "amdgpu") == 0 || strcmp(driver, "radeon") == 0 ||
      strcmp(driver, "i915") == 0 || strcmp(driver, "xe") == 0) {
    // Match the card's device symlink to its render node for VAAPI.
    char card_real[PATH_MAX];
    char card_dev[PATH_MAX];
    snprintf(card_dev, sizeof(card_dev), "/sys/class/drm/%s/device", chosen_card);
    if (realpath(card_dev, card_real)) {
      DIR *rd = opendir("/sys/class/drm");
      if (rd) {
        struct dirent *re;
        while ((re = readdir(rd)) != NULL) {
          if (strncmp(re->d_name, "renderD", 7) != 0) continue;
          char rdev[PATH_MAX], rreal[PATH_MAX];
          snprintf(rdev, sizeof(rdev), "/sys/class/drm/%s/device", re->d_name);
          if (realpath(rdev, rreal) && strcmp(rreal, card_real) == 0) {
            if (vaapi_node && cap) snprintf(vaapi_node, cap, "/dev/dri/%s", re->d_name);
            break;
          }
        }
        closedir(rd);
      }
    }
    return 1;
  }
  return 0;
}

static AVBufferRef *create_vaapi_device(const char *prefer, const char **used_path) {
  static __thread char chosen_path[64];
  const char *explicit_path = getenv("BLOODPLAYER_VAAPI_DEVICE");
  if (explicit_path && explicit_path[0]) {
    AVBufferRef *ref = NULL;
    if (av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_VAAPI, explicit_path, NULL, 0) == 0) {
      if (used_path) *used_path = explicit_path;
      return ref;
    }
    return NULL;
  }
  if (prefer && prefer[0]) {
    AVBufferRef *ref = NULL;
    if (av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_VAAPI, prefer, NULL, 0) == 0) {
      if (used_path) *used_path = prefer;
      return ref;
    }
  }
  for (int i = 128; i < 132; i++) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/dri/renderD%d", i);
    if (access(path, R_OK | W_OK) != 0) continue;
    AVBufferRef *ref = NULL;
    if (av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_VAAPI, path, NULL, 0) == 0) {
      snprintf(chosen_path, sizeof(chosen_path), "%s", path);
      if (used_path) *used_path = chosen_path;
      return ref;
    }
  }
  AVBufferRef *ref = NULL;
  if (av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_VAAPI, NULL, NULL, 0) == 0) return ref;
  return NULL;
}

// Auto policy: without a GPU presenter, hardware pays off for large frames and heavier
// codecs (keeps small H.264 on the low-TTFF CPU path). With `--present dmabuf` (zero-copy
// flag) auto allows hardware for every supported clip so the GPU pipeline is fully used.
static bool hw_policy_allows(uint64_t flags, const AVStream *st) {
  unsigned mode = (unsigned)((flags >> BP_HW_SHIFT) & BP_HW_MASK);
  if (mode == BP_HW_NONE) return false;
  if (mode == BP_HW_VAAPI || mode == BP_HW_NVDEC) return true;
  if (flags & BP_OPEN_ZEROCOPY) return true;
  enum AVCodecID cid = st->codecpar->codec_id;
  int64_t area = (int64_t)st->codecpar->width * (int64_t)st->codecpar->height;
  if (cid == AV_CODEC_ID_HEVC || cid == AV_CODEC_ID_AV1 || cid == AV_CODEC_ID_VP9)
    return area >= 1280 * 720;
  return area >= 1920 * 1080;
}

static const AVCodec *choose_decoder(enum AVCodecID cid) {
  const AVCodec *codec = avcodec_find_decoder(cid);
  if (cid == AV_CODEC_ID_AV1) {
    const AVCodec *dav1d = avcodec_find_decoder_by_name("libdav1d");
    if (dav1d) codec = dav1d;
  }
  return codec;
}

static const AVCodec *choose_decoder_for_hw(enum AVCodecID cid, int backend) {
  if (cid == AV_CODEC_ID_AV1 && backend == 2) {
    const AVCodec *native = avcodec_find_decoder(cid);
    if (native && codec_supports_cuda(native)) return native;
  }
  return choose_decoder(cid);
}

static int try_open_vaapi(BpMedia *m, const AVCodec *codec, AVStream *st, uint64_t flags,
                          const char *prefer_node) {
  AVBufferRef *dev = create_vaapi_device(prefer_node, NULL);
  if (!dev) return -1;
  AVCodecContext *hdec = avcodec_alloc_context3(codec);
  if (!hdec) {
    av_buffer_unref(&dev);
    return -1;
  }
  int r = avcodec_parameters_to_context(hdec, st->codecpar);
  if (r < 0) {
    avcodec_free_context(&hdec);
    av_buffer_unref(&dev);
    return -1;
  }
  hdec->pkt_timebase = st->time_base;
  unsigned tm = (unsigned)(flags & BP_THREAD_MASK);
  bool hw_hybrid = (tm == 3) && !m->switched;
  if (tm == 2 || (tm == 3 && !hw_hybrid)) {
    int tc = env_frame_threads();
    hdec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    hdec->thread_count = tc;
  } else if (tm == 0) {
    hdec->thread_type = FF_THREAD_SLICE;
    hdec->thread_count = 0;
  } else {
    hdec->thread_type = FF_THREAD_SLICE;
    hdec->thread_count = 1;
  }
  hdec->extra_hw_frames = 16;
  hdec->get_format = get_vaapi_format;
  hdec->opaque = m;
  hdec->hw_device_ctx = av_buffer_ref(dev);
  r = avcodec_open2(hdec, codec, NULL);
  if (r < 0) {
    avcodec_free_context(&hdec);
    av_buffer_unref(&dev);
    return -1;
  }
  if (m->hw_device) av_buffer_unref(&m->hw_device);
  m->dec = hdec;
  m->hw_device = dev;
  m->hw_active = 1;
  m->hw_backend = 1;
  m->hybrid = hw_hybrid ? 1 : 0;
  return 0;
}

static int try_open_cuda(BpMedia *m, const AVCodec *codec, AVStream *st) {
  const char *devspec = getenv("BLOODPLAYER_CUDA_DEVICE");
  AVBufferRef *dev = NULL;
  AVDictionary *opts = NULL;
  // Share CUDA's primary context so the GPU presenter's CUDA-GL interop can copy NVDEC
  // frames without a context switch/cross-context pointer problem.
  av_dict_set(&opts, "primary_ctx", "1", 0);
  int r = av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_CUDA,
                                 (devspec && devspec[0]) ? devspec : NULL, opts, 0);
  av_dict_free(&opts);
  if (r < 0) return -1;
  AVCodecContext *hdec = avcodec_alloc_context3(codec);
  if (!hdec) {
    av_buffer_unref(&dev);
    return -1;
  }
  r = avcodec_parameters_to_context(hdec, st->codecpar);
  if (r < 0) {
    avcodec_free_context(&hdec);
    av_buffer_unref(&dev);
    return -1;
  }
  hdec->pkt_timebase = st->time_base;
  hdec->thread_type = FF_THREAD_SLICE;
  hdec->thread_count = 1;
  hdec->extra_hw_frames = 16;
  hdec->get_format = get_cuda_format;
  hdec->opaque = m;
  hdec->hw_device_ctx = av_buffer_ref(dev);
  r = avcodec_open2(hdec, codec, NULL);
  if (r < 0) {
    avcodec_free_context(&hdec);
    av_buffer_unref(&dev);
    return -1;
  }
  if (m->hw_device) av_buffer_unref(&m->hw_device);
  m->dec = hdec;
  m->hw_device = dev;
  m->hw_active = 1;
  m->hw_backend = 2;
  m->hybrid = 0;
  return 0;
}

// Open m->dec for stream `st`. Honors decode-thread and hardware modes in `flags`, with
// platform autodetection (NVIDIA -> NVDEC/CUDA, AMD/Intel -> VAAPI) for `--hw auto`.
static int open_codec(BpMedia *m, AVStream *st, uint64_t flags) {
  enum AVCodecID cid = st->codecpar->codec_id;
  bool still = m->fmt && name_is_still(m->fmt->iformat->name);
  unsigned hw_mode = (unsigned)((flags >> BP_HW_SHIFT) & BP_HW_MASK);
  if (!still && hw_mode != BP_HW_NONE && hw_policy_allows(flags, st)) {
    int preferred = 0;
    char vaapi_node[64] = "";
    if (hw_mode == BP_HW_VAAPI) {
      preferred = 1;
    } else if (hw_mode == BP_HW_NVDEC) {
      preferred = 2;
    } else {
      const char *envb = getenv("BLOODPLAYER_HW_BACKEND");
      if (envb && *envb) {
        if (strcmp(envb, "vaapi") == 0) preferred = 1;
        else if (strcmp(envb, "nvdec") == 0 || strcmp(envb, "cuda") == 0) preferred = 2;
        else if (strcmp(envb, "none") == 0) preferred = 0;
      }
      if (preferred == 0) preferred = detect_display_hw(vaapi_node, sizeof(vaapi_node));
      if (preferred == 0) preferred = 1; // unknown platform: try VAAPI, then CUDA
    }
    int order[2];
    int n = 0;
    if (preferred) order[n++] = preferred;
    if (hw_mode == BP_HW_AUTO && preferred) order[n++] = (preferred == 1) ? 2 : 1;
    for (int i = 0; i < n; i++) {
      int b = order[i];
      const AVCodec *codec = choose_decoder_for_hw(cid, b);
      if (!codec) continue;
      if (b == 1 && codec_supports_vaapi(codec)) {
        if (try_open_vaapi(m, codec, st, flags, vaapi_node) == 0) return 0;
      } else if (b == 2 && codec_supports_cuda(codec)) {
        if (try_open_cuda(m, codec, st) == 0) return 0;
      }
    }
  }
  const AVCodec *codec = choose_decoder(cid);
  if (!codec) {
    media_error(m, "no decoder for codec id %d", (int)cid);
    return -1;
  }
  AVCodecContext *dec = avcodec_alloc_context3(codec);
  if (!dec) {
    media_error(m, "out of memory");
    return -1;
  }
  int r = avcodec_parameters_to_context(dec, st->codecpar);
  if (r < 0) {
    media_error(m, "avcodec_parameters_to_context: %s", ff_err(r));
    avcodec_free_context(&dec);
    return -1;
  }
  dec->pkt_timebase = st->time_base;
  unsigned mode = (unsigned)(flags & BP_THREAD_MASK);
  bool auto_hybrid = (mode == 3) && !m->switched;
  if (mode == 0) {
    dec->thread_type = FF_THREAD_SLICE;
    dec->thread_count = 0;
  } else if (mode == 1 || auto_hybrid) {
    // Single-threaded: lowest time to first frame. Auto mode starts here and switches to
    // frame threads before playback continues (see switch_to_frame_threads).
    dec->thread_type = FF_THREAD_SLICE;
    dec->thread_count = 1;
  } else if (mode == 2 || mode == 3) {
    dec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
    dec->thread_count = env_frame_threads();
  }
  r = avcodec_open2(dec, codec, NULL);
  if (r < 0) {
    media_error(m, "avcodec_open2(%s): %s", codec->name, ff_err(r));
    avcodec_free_context(&dec);
    return -1;
  }
  m->dec = dec;
  m->hw_active = 0;
  m->hw_backend = 0;
  m->hybrid = auto_hybrid ? 1 : 0;
  if (m->hw_device) av_buffer_unref(&m->hw_device);
  return 0;
}

// Replace a failed hardware decoder with a software decoder (used on first-decode failure).
static int fallback_to_software(BpMedia *m) {
  if (!m->fmt || m->stream_idx < 0) return -1;
  if (m->dec) avcodec_free_context(&m->dec);
  if (m->hw_device) av_buffer_unref(&m->hw_device);
  m->hw_active = 0;
  m->hw_backend = 0;
  uint64_t sw_flags = m->open_flags & ~(BP_HW_MASK << BP_HW_SHIFT);
  m->open_flags = sw_flags;
  AVStream *st = m->fmt->streams[m->stream_idx];
  if (open_codec(m, st, sw_flags) != 0) return -1;
  avcodec_flush_buffers(m->dec);
  m->flushed = 0;
  m->has_pending = 0;
  return 0;
}

static int env_frame_threads(void) {
  const char *s = getenv("BLOODPLAYER_FRAME_THREADS");
  if (s && *s) {
    int n = atoi(s);
    if (n > 0 && n <= 64) return n;
  }
  return 0;
}

// Auto/hybrid mode: reopen the decoder with frame threading positioned just after the frame
// currently on screen, so playback frames (frame 2 onward) come from a pipelined decoder.
// Returns 0 even on failure (the existing single-thread decoder keeps working).
static int switch_to_frame_threads(BpMedia *m) {
  if (!m->hybrid || m->switched || m->kind != 0) {
    m->hybrid = 0;
    return 0;
  }
  m->hybrid = 0;
  m->switched = 1;
  AVCodecContext *old_dec = m->dec;
  AVBufferRef *old_hw = m->hw_device;
  m->dec = NULL;
  m->hw_device = NULL;
  uint64_t old_flags = m->open_flags;
  m->open_flags = (m->open_flags & ~BP_THREAD_MASK) | 2u;
  AVStream *st = m->fmt->streams[m->stream_idx];
  if (open_codec(m, st, m->open_flags) != 0) {
    // Restore the single-threaded decoder untouched; playback continues (just slower).
    if (m->hw_device) av_buffer_unref(&m->hw_device);
    m->dec = old_dec;
    m->hw_device = old_hw;
    m->open_flags = old_flags;
    return 0;
  }
  if (old_dec) avcodec_free_context(&old_dec);
  if (old_hw) av_buffer_unref(&old_hw);
  m->flushed = 0;
  m->has_pending = 0;
  int64_t cur = m->cur_pts_ns;
  int64_t ts = m->offset_pts +
               av_rescale_q(cur > 0 ? cur : 0, (AVRational){1, 1000000000}, m->tb);
  int sr = av_seek_frame(m->fmt, m->stream_idx, ts, AVSEEK_FLAG_BACKWARD);
  if (sr < 0) {
    // Container cannot seek from this point (e.g. GIF): keep software decoder at start.
    if (reopen_stream(m) != 0) return 0;
  } else {
    avcodec_flush_buffers(m->dec);
  }
  m->started = 1;
  for (;;) {
    int64_t pts = 0;
    int r = decode_raw(m, &pts, NULL);
    if (r < 0) break;
    if (r == 1) {
      m->flushed = 1;
      break;
    }
    if (pts > cur + 500) {
      av_frame_unref(m->pending);
      av_frame_move_ref(m->pending, m->raw);
      m->has_pending = 1;
      m->pending_pts_ns = pts;
      break;
    }
  }
  m->just_switched = 1;
  return 0;
}

// Reopen the same path from the beginning. Used for containers that cannot seek (e.g. GIF).
static int reopen_stream(BpMedia *m) {
  av_frame_unref(m->cur);
  av_frame_unref(m->pending);
  av_frame_unref(m->raw);
  m->has_frame = 0;
  m->has_pending = 0;
  m->flushed = 0;
  m->started = 0;
  m->cur_pts_ns = 0;
  m->pending_pts_ns = 0;
  m->cur_index = 0;
  av_frame_unref(m->decoded);
  if (m->fmt) avformat_close_input(&m->fmt);
  if (m->dec) avcodec_free_context(&m->dec);
  if (m->hw_device) av_buffer_unref(&m->hw_device);
  AVDictionary *ropts = NULL;
  apply_open_options(&ropts, m->path);
  int r = avformat_open_input(&m->fmt, m->path, NULL, &ropts);
  av_dict_free(&ropts);
  if (r < 0) {
    media_error(m, "reopen %s: %s", m->path, ff_err(r));
    return -1;
  }
  r = avformat_find_stream_info(m->fmt, NULL);
  if (r < 0) {
    media_error(m, "reopen find_stream_info: %s", ff_err(r));
    return -1;
  }
  int si = find_video_stream(m->fmt);
  if (si < 0) {
    media_error(m, "reopen: no video stream");
    return -1;
  }
  m->stream_idx = si;
  AVStream *st = m->fmt->streams[si];
  m->tb = st->time_base;
  m->offset_pts = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
  if (open_codec(m, st, m->open_flags) != 0) return -1;
  m->opened = true;
  return 0;
}

// Reopen the source and seek back to the last displayed frame after a mid-stream read error
// (dropped HTTP connection, transient network failure or damaged tail).
static int recover_stream(BpMedia *m) {
  m->in_recover = 1;
  int64_t target = m->cur_pts_ns;
  int prev_stream = m->stream_idx;
  av_frame_unref(m->pending);
  av_frame_unref(m->raw);
  av_frame_unref(m->decoded);
  m->has_pending = 0;
  m->flushed = 0;
  m->started = 0;
  if (m->fmt) avformat_close_input(&m->fmt);
  if (m->dec) avcodec_free_context(&m->dec);
  if (m->hw_device) av_buffer_unref(&m->hw_device);
  m->hw_active = 0;
  m->hw_backend = 0;
  AVDictionary *opts = NULL;
  apply_open_options(&opts, m->path);
  int r = avformat_open_input(&m->fmt, m->path, NULL, &opts);
  av_dict_free(&opts);
  if (r < 0) {
    m->in_recover = 0;
    return -1;
  }
  if (avformat_find_stream_info(m->fmt, NULL) < 0) {
    m->in_recover = 0;
    return -1;
  }
  int si = -1;
  if (prev_stream >= 0 && prev_stream < (int)m->fmt->nb_streams &&
      m->fmt->streams[prev_stream]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
    si = prev_stream;
  }
  if (si < 0) si = find_video_stream(m->fmt);
  if (si < 0) {
    m->in_recover = 0;
    return -1;
  }
  m->stream_idx = si;
  AVStream *st = m->fmt->streams[si];
  m->tb = st->time_base;
  m->offset_pts = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
  // Recovery always reopens in software decode mode: it is compatibility-first, avoids a
  // second hardware init stall, and keeps the resumption frame an ordinary software AVFrame.
  uint64_t rflags = m->open_flags & ~(BP_HW_MASK << BP_HW_SHIFT);
  if (open_codec(m, st, rflags) != 0) {
    m->in_recover = 0;
    return -1;
  }
  if (m->kind == 0) {
    int64_t ts = m->offset_pts +
                 av_rescale_q(target > 0 ? target : 0, (AVRational){1, 1000000000}, m->tb);
    if (av_seek_frame(m->fmt, si, ts, AVSEEK_FLAG_BACKWARD) < 0) {
      m->in_recover = 0;
      return -1;
    }
    avcodec_flush_buffers(m->dec);
    m->flushed = 0;
    // Discard the replayed keyframe and frames up to the displayed one so the next
    // decode_raw call returns the following frame in order.
    int64_t cur_ns = target;
    for (;;) {
      int rr = decode_raw(m, &cur_ns, NULL);
      if (rr != 0) {
        if (rr == 1) m->flushed = 1;
        break;
      }
      if (cur_ns >= target - 500) {
        // This frame is the resumption point; keep it as the next frame to present.
        av_frame_unref(m->pending);
        av_frame_move_ref(m->pending, m->raw);
        m->has_pending = 1;
        m->pending_pts_ns = cur_ns;
        break;
      }
    }
  }
  m->started = 1;
  m->recover_attempts++;
  m->recoveries++;
  m->in_recover = 0;
  return 0;
}

static int bp_media_track_label(uint64_t handle, int subtitle, uint64_t ordinal, uint8_t *out,
                                uint64_t cap) {
  BpMedia *m = lookup(handle);
  if (!m || !m->fmt || !out || cap == 0) return 0;
  int n = subtitle ? m->sub_count : m->audio_count;
  if ((int)ordinal >= n) return 0;
  int si = subtitle ? m->sub_streams[ordinal] : m->audio_streams[ordinal];
  AVStream *st = m->fmt->streams[si];
  const char *codec = avcodec_get_name(st->codecpar->codec_id);
  char lang[32] = "";
  char title[64] = "";
  AVDictionaryEntry *e = av_dict_get(st->metadata, "language", NULL, 0);
  if (e && e->value) snprintf(lang, sizeof(lang), "%s", e->value);
  e = av_dict_get(st->metadata, "title", NULL, 0);
  if (e && e->value) snprintf(title, sizeof(title), "%s", e->value);
  char buf[256];
  if (subtitle) {
    if (title[0])
      snprintf(buf, sizeof(buf), "%s (%s, %s)", title, lang[0] ? lang : "und", codec);
    else
      snprintf(buf, sizeof(buf), "%s (%s%s)", lang[0] ? lang : "und", codec, ":subtitle");
  } else {
    int ch = st->codecpar->ch_layout.nb_channels;
    if (title[0])
      snprintf(buf, sizeof(buf), "%s (%s, %s, %dch)", title, lang[0] ? lang : "und", codec, ch);
    else
      snprintf(buf, sizeof(buf), "%s (%s, %dch)", codec, lang[0] ? lang : "und", ch);
  }
  size_t len = strlen(buf);
  if (len > cap) len = (size_t)cap;
  memcpy(out, buf, len);
  return (int)len;
}

static uint64_t bp_media_track_language(uint64_t handle, int subtitle, uint64_t ordinal,
                                        uint8_t *out, uint64_t cap) {
  BpMedia *m = lookup(handle);
  if (!m || !m->fmt || !out || cap == 0) return 0;
  int n = subtitle ? m->sub_count : m->audio_count;
  if ((int)ordinal >= n) return 0;
  int si = subtitle ? m->sub_streams[ordinal] : m->audio_streams[ordinal];
  AVStream *st = m->fmt->streams[si];
  AVDictionaryEntry *e = av_dict_get(st->metadata, "language", NULL, 0);
  if (!e || !e->value) return 0;
  size_t len = strlen(e->value);
  if (len > cap) len = (size_t)cap;
  memcpy(out, e->value, len);
  return (uint64_t)len;
}

BP_EXPORT uint64_t bloodplayer_media_audio_language(uint64_t handle, uint64_t ordinal,
                                                    uint8_t *out, uint64_t cap) {
  return bp_media_track_language(handle, 0, ordinal, out, cap);
}

BP_EXPORT uint64_t bloodplayer_media_sub_language(uint64_t handle, uint64_t ordinal,
                                                  uint8_t *out, uint64_t cap) {
  return bp_media_track_language(handle, 1, ordinal, out, cap);
}

BP_EXPORT uint64_t bloodplayer_media_audio_tracks(uint64_t handle) {
  BpMedia *m = lookup(handle);
  return m ? (uint64_t)m->audio_count : 0;
}

BP_EXPORT uint64_t bloodplayer_media_sub_tracks(uint64_t handle) {
  BpMedia *m = lookup(handle);
  return m ? (uint64_t)m->sub_count : 0;
}

BP_EXPORT uint64_t bloodplayer_media_audio_label(uint64_t handle, uint64_t ordinal,
                                                 uint8_t *out, uint64_t cap) {
  return (uint64_t)bp_media_track_label(handle, 0, ordinal, out, cap);
}

BP_EXPORT uint64_t bloodplayer_media_sub_label(uint64_t handle, uint64_t ordinal, uint8_t *out,
                                               uint64_t cap) {
  return (uint64_t)bp_media_track_label(handle, 1, ordinal, out, cap);
}

int bp_media_audio_stream(uint64_t handle, int ordinal) {
  BpMedia *m = lookup(handle);
  if (!m || ordinal < 0 || ordinal >= m->audio_count) return -1;
  return m->audio_streams[ordinal];
}

int bp_media_sub_stream(uint64_t handle, int ordinal) {
  BpMedia *m = lookup(handle);
  if (!m || ordinal < 0 || ordinal >= m->sub_count) return -1;
  return m->sub_streams[ordinal];
}

// Decode an embedded cover-art picture (MP3/FLAC/M4A attached_pic) into m->cur as RGBA.
// Returns 1 when a cover was decoded; 0 leaves m->cur untouched for the ink backdrop fallback.
static int decode_attached_art(BpMedia *m, AVFormatContext *fmt) {
  for (unsigned i = 0; i < fmt->nb_streams; i++) {
    AVStream *st = fmt->streams[i];
    if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO ||
        !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) || st->attached_pic.size <= 0)
      continue;
    const AVCodec *vc = avcodec_find_decoder(st->codecpar->codec_id);
    if (!vc) continue;
    AVCodecContext *vdec = avcodec_alloc_context3(vc);
    AVFrame *frame = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    int ok = 0;
    if (vdec && frame && pkt && avcodec_parameters_to_context(vdec, st->codecpar) == 0 &&
        avcodec_open2(vdec, vc, NULL) == 0 && av_packet_ref(pkt, &st->attached_pic) == 0) {
      if (avcodec_send_packet(vdec, pkt) == 0 && avcodec_receive_frame(vdec, frame) == 0 &&
          frame->width > 0 && frame->height > 0) {
        av_frame_unref(m->cur);
        m->cur->format = AV_PIX_FMT_RGBA;
        m->cur->width = frame->width;
        m->cur->height = frame->height;
        if (av_frame_get_buffer(m->cur, 32) == 0) {
          struct SwsContext *sws =
              sws_getContext(frame->width, frame->height, (enum AVPixelFormat)frame->format,
                             frame->width, frame->height, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL,
                             NULL, NULL);
          if (sws) {
            uint8_t *dst[4] = {m->cur->data[0], NULL, NULL, NULL};
            int dst_ls[4] = {m->cur->linesize[0], 0, 0, 0};
            sws_scale(sws, (const uint8_t *const *)frame->data, frame->linesize, 0, frame->height,
                      dst, dst_ls);
            sws_freeContext(sws);
            ok = 1;
          }
        }
      }
    }
    if (pkt) av_packet_free(&pkt);
    if (frame) av_frame_free(&frame);
    if (vdec) avcodec_free_context(&vdec);
    if (ok) return 1;
  }
  return 0;
}

static int media_open_impl(BpMedia *m, const char *path, uint64_t flags) {
  uint64_t t0 = bp_mono_ns();
  if (getenv("BLOODPLAYER_FULL_INFO")) flags |= BP_OPEN_FULL_INFO;
  AVFormatContext *fmt = avformat_alloc_context();
  if (!fmt) {
    media_error(m, "out of memory");
    return -1;
  }
  if (!(flags & BP_OPEN_SLOW)) {
    // Fast startup: bound probing so find_stream_info does not read seconds of media.
    fmt->probesize = 262144;
    fmt->max_analyze_duration = 250000; // microseconds
  }
  AVDictionary *oopts = NULL;
  apply_open_options(&oopts, path);
  int r = avformat_open_input(&fmt, path, NULL, &oopts);
  av_dict_free(&oopts);
  if (r < 0) {
    media_error(m, "avformat_open_input(%s): %s", path, ff_err(r));
    if (fmt) avformat_close_input(&fmt);
    return -1;
  }
  // Fast startup: when the container already gave us everything the decoder needs, skip
  // avformat_find_stream_info's extra packet probing (saves ~3 ms on H.264 MP4 files).
  int need_info = 1;
  if (!(flags & BP_OPEN_FULL_INFO)) {
    int tsi = find_video_stream(fmt);
    if (tsi >= 0) {
      AVStream *s = fmt->streams[tsi];
      enum AVCodecID cid = s->codecpar->codec_id;
      bool needs_extradata = cid == AV_CODEC_ID_H264 || cid == AV_CODEC_ID_HEVC ||
                             cid == AV_CODEC_ID_AV1 || cid == AV_CODEC_ID_VP9 ||
                             cid == AV_CODEC_ID_VP8 || cid == AV_CODEC_ID_MPEG4 ||
                             cid == AV_CODEC_ID_MPEG2VIDEO;
      bool still = name_is_still(fmt->iformat->name);
      AVRational guessed = av_guess_frame_rate(fmt, s, NULL);
      bool fps_ok = still || (s->avg_frame_rate.num > 0 && s->avg_frame_rate.den > 0) ||
                    (s->r_frame_rate.num > 0 && s->r_frame_rate.den > 0) ||
                    (guessed.num > 0 && guessed.den > 0);
      bool dur_ok = still || fmt->duration != AV_NOPTS_VALUE || s->duration != AV_NOPTS_VALUE;
      if (cid != AV_CODEC_ID_NONE && s->codecpar->width > 0 && s->codecpar->height > 0 &&
          (!needs_extradata || s->codecpar->extradata_size > 0) && fps_ok && dur_ok) {
        need_info = 0;
      }
    }
  }
  if (need_info) {
    r = avformat_find_stream_info(fmt, NULL);
    if (r < 0) {
      media_error(m, "avformat_find_stream_info: %s", ff_err(r));
      avformat_close_input(&fmt);
      return -1;
    }
  }
  int si = find_video_stream(fmt);
  int audio_only = 0;
  if (si < 0) {
    // Audio-only media (MP3/FLAC/WAV/Ogg/…): no video decoder; render an ink backdrop.
    si = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (si < 0) {
      media_error(m, "no video or audio stream in %s", path);
      avformat_close_input(&fmt);
      return -1;
    }
    audio_only = 1;
  }
  AVStream *st = fmt->streams[si];
  m->path = strdup(path);
  m->fmt = fmt;
  m->open_flags = flags;
  m->zero_copy = (flags & BP_OPEN_ZEROCOPY) ? 1 : 0;
  if (!audio_only) {
    if (open_codec(m, st, flags) != 0) {
      free(m->path);
      m->path = NULL;
      avformat_close_input(&m->fmt);
      return -1;
    }
    m->stream_idx = si;
  } else {
    m->stream_idx = -1;
  }
  m->tb = st->time_base;
  m->offset_pts = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
  bool still = !audio_only && name_is_still(fmt->iformat->name);
  m->kind = audio_only ? 2 : (still ? 1 : 0);
  if (audio_only || still) {
    m->fps = (AVRational){0, 1};
    m->duration_ns = 0;
    if (audio_only) {
      if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        m->duration_ns = fmt->duration * 1000;
      } else if (st->duration != AV_NOPTS_VALUE && st->duration > 0) {
        m->duration_ns = av_rescale_q(st->duration, st->time_base, (AVRational){1, 1000000000});
      }
    }
  } else {
    AVRational fps = av_guess_frame_rate(fmt, st, NULL);
    if (fps.num <= 0 || fps.den <= 0) fps = st->avg_frame_rate;
    if (fps.num <= 0 || fps.den <= 0) fps = st->r_frame_rate;
    if (fps.num <= 0 || fps.den <= 0) fps = (AVRational){30, 1};
    m->fps = fps;
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
      m->duration_ns = fmt->duration * 1000; // AV_TIME_BASE is microseconds
    } else if (st->duration != AV_NOPTS_VALUE && st->duration > 0) {
      m->duration_ns = av_rescale_q(st->duration, st->time_base, (AVRational){1, 1000000000});
    } else {
      m->duration_ns = 0;
    }
  }
  if (audio_only) {
    m->width = 0;
    m->height = 0;
  } else {
    m->width = st->codecpar->width > 0 ? st->codecpar->width : m->dec->width;
    m->height = st->codecpar->height > 0 ? st->codecpar->height : m->dec->height;
  }
  m->has_audio = 0;
  m->audio_count = 0;
  m->sub_count = 0;
  for (unsigned i = 0; i < fmt->nb_streams; i++) {
    enum AVMediaType mt = fmt->streams[i]->codecpar->codec_type;
    if (mt == AVMEDIA_TYPE_AUDIO) {
      m->has_audio = 1;
      if (m->audio_count < 32) m->audio_streams[m->audio_count++] = (int)i;
    } else if (mt == AVMEDIA_TYPE_SUBTITLE) {
      if (m->sub_count < 32) m->sub_streams[m->sub_count++] = (int)i;
    }
  }
  m->chapter_count = 0;
  for (unsigned ci = 0; ci < fmt->nb_chapters && m->chapter_count < BP_MAX_CHAPTERS; ci++) {
    AVChapter *ch = fmt->chapters[ci];
    if (!ch) continue;
    int k = m->chapter_count++;
    m->chapters[k].start_ns =
        av_rescale_q(ch->start, ch->time_base, (AVRational){1, 1000000000});
    m->chapters[k].end_ns = av_rescale_q(ch->end, ch->time_base, (AVRational){1, 1000000000});
    m->chapters[k].title[0] = '\0';
    AVDictionaryEntry *te = av_dict_get(ch->metadata, "title", NULL, 0);
    if (te && te->value) snprintf(m->chapters[k].title, sizeof(m->chapters[k].title), "%s", te->value);
  }
  m->codec_id = st->codecpar->codec_id;
  m->pix_fmt = audio_only ? AV_PIX_FMT_NONE : st->codecpar->format;
  m->bit_rate = fmt->bit_rate > 0 ? fmt->bit_rate : st->codecpar->bit_rate;
  m->n_frames = st->nb_frames;
  m->rotation = 0;
  const AVPacketSideData *sd =
      av_packet_side_data_get(st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data,
                              AV_PKT_DATA_DISPLAYMATRIX);
  if (sd && sd->size >= sizeof(int32_t) * 9) {
    const int32_t *mat = (const int32_t *)sd->data;
    if (mat[0] == 0 && mat[4] == 0) {
      double theta = atan2((double)mat[3], (double)mat[4]) * 180.0 / 3.14159265358979323846;
      int deg = (int)(theta < 0 ? theta - 45 : theta + 45) % 360;
      if (deg < 0) deg += 360;
      m->rotation = deg;
    }
  }
  m->cur = av_frame_alloc();
  m->pending = av_frame_alloc();
  m->raw = av_frame_alloc();
  m->decoded = av_frame_alloc();
  m->pkt = av_packet_alloc();
  if (!m->cur || !m->pending || !m->raw || !m->decoded || !m->pkt) {
    media_error(m, "out of memory");
    media_free(m);
    return -1;
  }
  if (audio_only) {
    // Use embedded cover art when present; otherwise a small RGBA ink/glow backdrop stands in
    // for video frames so every presenter (shm, dmabuf, PNG, UI overlays) works uniformly.
    if (!decode_attached_art(m, fmt)) {
      m->cur->format = AV_PIX_FMT_RGBA;
      m->cur->width = 320;
      m->cur->height = 180;
      if (av_frame_get_buffer(m->cur, 32) < 0) {
        media_error(m, "out of memory for audio backdrop");
        media_free(m);
        return -1;
      }
      for (int y = 0; y < 180; y++) {
        uint8_t *row = m->cur->data[0] + (size_t)y * (size_t)m->cur->linesize[0];
        for (int x = 0; x < 320; x++) {
          // Deep ink backdrop with a faint wine-red centre glow.
          double dx = ((double)x - 160.0) / 160.0, dy = ((double)y - 90.0) / 90.0;
          double g = 1.0 - (dx * dx + dy * dy) * 0.5;
          if (g < 0.0) g = 0.0;
          row[x * 4 + 0] = (uint8_t)(12.0 + 18.0 * g);
          row[x * 4 + 1] = (uint8_t)(10.0 + 5.0 * g);
          row[x * 4 + 2] = (uint8_t)(10.0 + 4.0 * g);
          row[x * 4 + 3] = 255;
        }
      }
    }
    m->has_frame = 1;
  }
  m->opened = true;
  m->opened_us = (bp_mono_ns() - t0) / 1000;
  return 0;
}

// --- prefetch thread ------------------------------------------------------------------

static void *prefetch_thread(void *arg) {
  BpMedia *m = arg;
  int r = media_open_impl(m, m->path, m->open_flags);
  if (r == 0 && m->kind != 2) {
    int64_t pts = 0;
    uint64_t us = 0;
    int fr;
    if (m->prefetch_start_ns <= 0)
      fr = media_next_impl(m, &pts, &us);
    else
      fr = media_seek_impl(m, m->prefetch_start_ns, &pts, &us);
    if (fr < 0 && m->hw_active) {
      // Hardware decode failed on the first frame: retry transparently on the CPU.
      if (fallback_to_software(m) == 0) {
        m->started = 0;
        if (m->prefetch_start_ns <= 0)
          fr = media_next_impl(m, &pts, &us);
        else
          fr = media_seek_impl(m, m->prefetch_start_ns, &pts, &us);
      }
    }
    if (fr < 0) r = -1;
    else if (fr == 1) r = 0; // empty stream: open succeeded, no frame yet
  }
  m->thread_result = r;
  return NULL;
}

// --- exported FFI: probe / open / prefetch --------------------------------------------

BP_EXPORT uint64_t bloodplayer_media_probe(const uint8_t *path, uint64_t path_len,
                                           uint64_t flags, uint64_t *out) {
  bp_clear_error();
  char *p = bp_strdup_slice(path, path_len, "path");
  if (!p) return 1;
  BpMedia tmp = {0};
  tmp.used = true;
  int r = media_open_impl(&tmp, p, flags);
  free(p);
  if (r != 0) {
    // media_free would free fmt etc. which are already cleaned on failure paths.
    if (tmp.fmt) avformat_close_input(&tmp.fmt);
    if (tmp.dec) avcodec_free_context(&tmp.dec);
    if (tmp.raw) av_frame_free(&tmp.raw);
    if (tmp.cur) av_frame_free(&tmp.cur);
    if (tmp.pending) av_frame_free(&tmp.pending);
    if (tmp.pkt) av_packet_free(&tmp.pkt);
    free(tmp.path);
    return 1;
  }
  out[0] = (uint64_t)tmp.kind;
  out[1] = (uint64_t)tmp.width;
  out[2] = (uint64_t)tmp.height;
  out[3] = (uint64_t)(tmp.fps.num > 0 ? tmp.fps.num : 0);
  out[4] = (uint64_t)(tmp.fps.den > 0 ? tmp.fps.den : 1);
  out[5] = (uint64_t)tmp.duration_ns;
  out[6] = (uint64_t)tmp.has_audio;
  out[7] = (uint64_t)tmp.codec_id;
  out[8] = (uint64_t)(tmp.pix_fmt + 1); // +1 so AV_PIX_FMT_NONE(-1) maps to 0
  out[9] = (uint64_t)(tmp.bit_rate > 0 ? tmp.bit_rate : 0);
  out[10] = (uint64_t)tmp.fmt->nb_streams;
  out[11] = (uint64_t)tmp.n_frames;
  out[12] = (uint64_t)tmp.rotation;
  out[13] = tmp.opened_us;
  out[14] = 0;
  out[15] = 0;
  media_free(&tmp);
  return 0;
}

BP_EXPORT uint64_t bloodplayer_media_prefetch(const uint8_t *path, uint64_t path_len,
                                              uint64_t flags, int64_t start_ns) {
  bp_clear_error();
  char *p = bp_strdup_slice(path, path_len, "path");
  if (!p) return 0;
  BpMedia *m = NULL;
  for (int i = 0; i < BP_MAX_MEDIA; i++) {
    if (!g_slots[i].used) {
      m = &g_slots[i];
      break;
    }
  }
  if (!m) {
    free(p);
    bp_set_error("too many open media handles");
    return 0;
  }
  memset(m, 0, sizeof(*m));
  m->used = true;
  m->opening = true;
  m->id = ++g_next_id;
  m->path = p;
  m->open_flags = flags;
  m->prefetch_start_ns = start_ns;
  if (pthread_create(&m->thread, NULL, prefetch_thread, m) != 0) {
    bp_set_error("pthread_create failed");
    media_free(m);
    return 0;
  }
  return m->id;
}

BP_EXPORT uint64_t bloodplayer_media_join(uint64_t token) {
  BpMedia *m = NULL;
  for (int i = 0; i < BP_MAX_MEDIA; i++) {
    if (g_slots[i].used && g_slots[i].id == token && g_slots[i].opening) {
      m = &g_slots[i];
      break;
    }
  }
  if (!m) {
    bp_set_error("invalid media prefetch token");
    return 0;
  }
  pthread_join(m->thread, NULL);
  m->opening = false;
  if (m->thread_result != 0) {
    bp_set_error("%s", m->errmsg[0] ? m->errmsg : "media open failed");
    media_free(m);
    return 0;
  }
  return m->id;
}

BP_EXPORT uint64_t bloodplayer_media_open(const uint8_t *path, uint64_t path_len,
                                          uint64_t flags) {
  bp_clear_error();
  char *p = bp_strdup_slice(path, path_len, "path");
  if (!p) return 0;
  BpMedia *m = NULL;
  for (int i = 0; i < BP_MAX_MEDIA; i++) {
    if (!g_slots[i].used) {
      m = &g_slots[i];
      break;
    }
  }
  if (!m) {
    free(p);
    bp_set_error("too many open media handles");
    return 0;
  }
  memset(m, 0, sizeof(*m));
  m->used = true;
  m->id = ++g_next_id;
  if (media_open_impl(m, p, flags) != 0) {
    free(p);
    media_free(m);
    return 0;
  }
  free(p);
  return m->id;
}

BP_EXPORT uint64_t bloodplayer_media_close(uint64_t handle) {
  BpMedia *m = lookup(handle);
  if (!m) return 0;
  media_free(m);
  return 0;
}

BP_EXPORT uint64_t bloodplayer_media_info(uint64_t handle, uint64_t *out) {
  BpMedia *m = lookup(handle);
  if (!m) {
    bp_set_error("invalid media handle");
    return 1;
  }
  out[0] = (uint64_t)m->kind;
  out[1] = (uint64_t)m->width;
  out[2] = (uint64_t)m->height;
  out[3] = (uint64_t)(m->fps.num > 0 ? m->fps.num : 0);
  out[4] = (uint64_t)(m->fps.den > 0 ? m->fps.den : 1);
  out[5] = (uint64_t)m->duration_ns;
  out[6] = (uint64_t)m->has_audio;
  out[7] = (uint64_t)m->codec_id;
  out[8] = (uint64_t)(m->pix_fmt + 1);
  out[9] = (uint64_t)(m->bit_rate > 0 ? m->bit_rate : 0);
  out[10] = (uint64_t)m->fmt->nb_streams;
  out[11] = (uint64_t)(m->kind == 1 ? 1 : 0);
  out[12] = (uint64_t)m->rotation;
  out[13] = m->opened_us;
  out[14] = m->last_decode_us;
  out[15] = m->frames_decoded;
  return 0;
}

BP_EXPORT uint64_t bloodplayer_media_next(uint64_t handle, uint64_t *out) {
  BpMedia *m = lookup(handle);
  if (!m) {
    bp_set_error("invalid media handle");
    return 2;
  }
  int64_t pts = 0;
  uint64_t us = 0;
  int r = media_next_impl(m, &pts, &us);
  if (r < 0) return 2;
  out[0] = (uint64_t)pts;
  out[1] = us;
  out[2] = (uint64_t)m->cur_index;
  out[3] = (uint64_t)m->cur->width;
  out[4] = (uint64_t)m->cur->height;
  return r == 1 ? 1 : 0;
}

BP_EXPORT uint64_t bloodplayer_media_seek(uint64_t handle, int64_t t_ns, uint64_t *out) {
  BpMedia *m = lookup(handle);
  if (!m) {
    bp_set_error("invalid media handle");
    return 2;
  }
  int64_t pts = 0;
  uint64_t us = 0;
  int r = media_seek_impl(m, t_ns, &pts, &us);
  out[0] = (uint64_t)pts;
  out[1] = us;
  out[2] = (uint64_t)m->cur_index;
  out[3] = (uint64_t)m->cur->width;
  out[4] = (uint64_t)m->cur->height;
  return r < 0 ? 2 : (r == 1 ? 1 : 0);
}

BP_EXPORT uint64_t bloodplayer_media_pts(uint64_t handle, uint64_t *out) {
  BpMedia *m = lookup(handle);
  if (!m) {
    bp_set_error("invalid media handle");
    return 1;
  }
  out[0] = (uint64_t)m->cur_pts_ns;
  out[1] = (uint64_t)m->cur_index;
  out[2] = m->has_frame ? 1 : 0;
  out[3] = (uint64_t)m->cur->width;
  out[4] = (uint64_t)m->cur->height;
  return 0;
}

// --- PNG dump -------------------------------------------------------------------------

BP_EXPORT uint64_t bloodplayer_media_save_png(uint64_t handle, const uint8_t *path,
                                              uint64_t path_len) {
  bp_clear_error();
  BpMedia *m = lookup(handle);
  if (!m) {
    bp_set_error("invalid media handle");
    return 1;
  }
  if (!m->has_frame) {
    bp_set_error("no decoded frame to save");
    return 1;
  }
  char *p = bp_strdup_slice(path, path_len, "path");
  if (!p) return 1;
  // Hardware frames (zero-copy mode) are downloaded on demand for PNG export.
  AVFrame *tmp = NULL;
  AVFrame *src = m->cur;
  if (src->format == AV_PIX_FMT_VAAPI || src->format == AV_PIX_FMT_CUDA) {
    tmp = av_frame_alloc();
    if (!tmp || av_hwframe_transfer_data(tmp, src, 0) < 0) {
      bp_set_error("cannot download hardware frame for PNG export");
      if (tmp) av_frame_free(&tmp);
      free(p);
      return 1;
    }
    tmp->pts = src->pts;
    tmp->best_effort_timestamp = src->best_effort_timestamp;
    src = tmp;
  }
  const AVCodec *enc_codec = avcodec_find_encoder(AV_CODEC_ID_PNG);
  if (!enc_codec) {
    free(p);
    if (tmp) av_frame_free(&tmp);
    bp_set_error("PNG encoder unavailable");
    return 1;
  }
  AVCodecContext *enc = avcodec_alloc_context3(enc_codec);
  if (!enc) {
    free(p);
    if (tmp) av_frame_free(&tmp);
    bp_set_error("out of memory");
    return 1;
  }
  enc->width = src->width;
  enc->height = src->height;
  enc->pix_fmt = AV_PIX_FMT_RGBA;
  enc->time_base = (AVRational){1, 25};
  int r = avcodec_open2(enc, enc_codec, NULL);
  if (r < 0) {
    bp_set_error("PNG encoder open: %s", ff_err(r));
    avcodec_free_context(&enc);
    free(p);
    if (tmp) av_frame_free(&tmp);
    return 1;
  }
  AVFrame *rgb = av_frame_alloc();
  rgb->format = enc->pix_fmt;
  rgb->width = enc->width;
  rgb->height = enc->height;
  r = av_frame_get_buffer(rgb, 32);
  if (r < 0) {
    bp_set_error("PNG frame buffer: %s", ff_err(r));
    av_frame_free(&rgb);
    avcodec_free_context(&enc);
    free(p);
    if (tmp) av_frame_free(&tmp);
    return 1;
  }
  struct SwsContext *sws = sws_getContext(src->width, src->height,
                                          (enum AVPixelFormat)src->format, enc->width,
                                          enc->height, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL,
                                          NULL, NULL);
  if (!sws) {
    bp_set_error("sws_getContext failed for PNG");
    av_frame_free(&rgb);
    avcodec_free_context(&enc);
    free(p);
    if (tmp) av_frame_free(&tmp);
    return 1;
  }
  sws_scale(sws, (const uint8_t *const *)src->data, src->linesize, 0, src->height, rgb->data,
            rgb->linesize);
  sws_freeContext(sws);
  if (tmp) av_frame_free(&tmp);
  rgb->pts = 0;
  r = avcodec_send_frame(enc, rgb);
  av_frame_free(&rgb);
  if (r < 0) {
    bp_set_error("PNG encode: %s", ff_err(r));
    avcodec_free_context(&enc);
    free(p);
    return 1;
  }
  (void)avcodec_send_frame(enc, NULL);
  FILE *f = fopen(p, "wb");
  if (!f) {
    bp_set_error("cannot write %s: %s", p, strerror(errno));
    avcodec_free_context(&enc);
    free(p);
    return 1;
  }
  AVPacket *pkt = av_packet_alloc();
  uint64_t written = 0;
  int ok = 1;
  for (;;) {
    r = avcodec_receive_packet(enc, pkt);
    if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
    if (r < 0) {
      bp_set_error("PNG receive: %s", ff_err(r));
      ok = 0;
      break;
    }
    if (fwrite(pkt->data, 1, (size_t)pkt->size, f) != (size_t)pkt->size) {
      bp_set_error("write failed: %s", strerror(errno));
      ok = 0;
      av_packet_unref(pkt);
      break;
    }
    written += (uint64_t)pkt->size;
    av_packet_unref(pkt);
  }
  av_packet_free(&pkt);
  if (fclose(f) != 0 && ok) {
    bp_set_error("close failed: %s", strerror(errno));
    ok = 0;
  }
  avcodec_free_context(&enc);
  free(p);
  return ok && written > 0 ? 0 : 1;
}

// --- render current frame into a presentation buffer ----------------------------------

int bp_media_has_frame(uint64_t handle) {
  BpMedia *m = lookup(handle);
  return m && m->has_frame ? 1 : 0;
}

int bp_media_render_current(uint64_t handle, uint8_t *dst, int dst_stride, int win_w,
                            int win_h, int mode, uint64_t rect[6], uint64_t *sws_us) {
  BpMedia *m = lookup(handle);
  if (!m) {
    bp_set_error("invalid media handle");
    return -1;
  }
  if (!m->has_frame) {
    bp_set_error("no frame decoded yet");
    return -1;
  }
  int sw = m->cur->width, sh = m->cur->height;
  if (sw <= 0 || sh <= 0) {
    bp_set_error("decoded frame has no pixels");
    return -1;
  }
  int dw, dh, x, y;
  bool actual = mode == BP_ZOOM_ACTUAL && sw <= win_w && sh <= win_h;
  if (mode == BP_ZOOM_FILL) {
    // Fill/stretch: ignore aspect ratio and fill the whole window.
    dw = win_w;
    dh = win_h;
  } else if (actual) {
    dw = sw;
    dh = sh;
  } else {
    double sx = (double)win_w / (double)sw;
    double sy = (double)win_h / (double)sh;
    double s = sx < sy ? sx : sy;
    dw = (int)(sw * s + 0.5);
    dh = (int)(sh * s + 0.5);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > win_w) dw = win_w;
    if (dh > win_h) dh = win_h;
  }
  x = (win_w - dw) / 2;
  y = (win_h - dh) / 2;

  uint64_t t0 = bp_mono_ns();
  if (!m->sws || m->sws_src_w != sw || m->sws_src_h != sh || m->sws_src_fmt != m->cur->format ||
      m->sws_dst_w != dw || m->sws_dst_h != dh) {
    m->sws = sws_getCachedContext(m->sws, sw, sh, (enum AVPixelFormat)m->cur->format, dw, dh,
                                  AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
    if (!m->sws) {
      bp_set_error("sws_getCachedContext failed");
      return -1;
    }
    m->sws_src_w = sw;
    m->sws_src_h = sh;
    m->sws_src_fmt = m->cur->format;
    m->sws_dst_w = dw;
    m->sws_dst_h = dh;
  }
  uint8_t *dst_ptr = dst + (size_t)y * (size_t)dst_stride + (size_t)x * 4;
  uint8_t *dst_slice[4] = {dst_ptr, NULL, NULL, NULL};
  int dst_linesize[4] = {dst_stride, 0, 0, 0};
  sws_scale(m->sws, (const uint8_t *const *)m->cur->data, m->cur->linesize, 0, sh, dst_slice,
            dst_linesize);
  if (sws_us) *sws_us = (bp_mono_ns() - t0) / 1000;
  rect[0] = (uint64_t)x;
  rect[1] = (uint64_t)y;
  rect[2] = (uint64_t)dw;
  rect[3] = (uint64_t)dh;
  rect[4] = (uint64_t)win_w;
  rect[5] = (uint64_t)win_h;
  return 0;
}

// --- names for state output -----------------------------------------------------------

BP_EXPORT uint64_t bloodplayer_codec_name(uint64_t codec_id, uint8_t *out, uint64_t cap) {
  const char *name = avcodec_get_name((enum AVCodecID)codec_id);
  if (!name) name = "unknown";
  size_t len = strlen(name);
  if (len > cap) len = (size_t)cap;
  if (out && cap) memcpy(out, name, len);
  return (uint64_t)len;
}

BP_EXPORT uint64_t bloodplayer_pix_fmt_name(uint64_t fmt_plus1, uint8_t *out, uint64_t cap) {
  const char *name = "none";
  if (fmt_plus1 > 0) {
    const char *n = av_get_pix_fmt_name((enum AVPixelFormat)(fmt_plus1 - 1));
    if (n) name = n;
  }
  size_t len = strlen(name);
  if (len > cap) len = (size_t)cap;
  if (out && cap) memcpy(out, name, len);
  return (uint64_t)len;
}

BP_EXPORT uint64_t bloodplayer_media_hw(uint64_t handle) {
  BpMedia *m = lookup(handle);
  return (m && m->hw_active) ? 1 : 0;
}

BP_EXPORT uint64_t bloodplayer_media_playback(uint64_t handle) {
  BpMedia *m = lookup(handle);
  if (m) m->want_switch = 1;
  return 0;
}

// Do the one-time auto/hybrid single-thread -> frame-thread decoder switch now, before the
// playback clock (and audio) starts, so the switch latency does not make video lag audio.
BP_EXPORT uint64_t bloodplayer_media_prepare_playback(uint64_t handle) {
  BpMedia *m = lookup(handle);
  if (!m) return 0;
  m->want_switch = 1;
  if (m->hybrid && m->has_frame && m->kind == 0) (void)switch_to_frame_threads(m);
  return 0;
}

BP_EXPORT uint64_t bloodplayer_media_take_switched(uint64_t handle) {
  BpMedia *m = lookup(handle);
  if (!m) return 0;
  uint64_t v = m->just_switched ? 1 : 0;
  m->just_switched = 0;
  return v;
}

AVFrame *bp_media_current_frame(uint64_t handle) {
  BpMedia *m = lookup(handle);
  return (m && m->has_frame) ? m->cur : NULL;
}

BP_EXPORT uint64_t bloodplayer_media_chapters(uint64_t handle) {
  BpMedia *m = lookup(handle);
  return m ? (uint64_t)m->chapter_count : 0;
}

BP_EXPORT uint64_t bloodplayer_media_chapter_info(uint64_t handle, uint64_t idx,
                                                  uint64_t *out) {
  BpMedia *m = lookup(handle);
  if (!m || idx >= (uint64_t)m->chapter_count || !out) return 1;
  out[0] = (uint64_t)m->chapters[idx].start_ns;
  out[1] = (uint64_t)m->chapters[idx].end_ns;
  return 0;
}

BP_EXPORT uint64_t bloodplayer_media_chapter_title(uint64_t handle, uint64_t idx,
                                                   uint8_t *out, uint64_t cap) {
  BpMedia *m = lookup(handle);
  if (!m || idx >= (uint64_t)m->chapter_count) return 0;
  size_t len = strlen(m->chapters[idx].title);
  if (len > cap) len = (size_t)cap;
  if (out && cap) memcpy(out, m->chapters[idx].title, len);
  return (uint64_t)len;
}

BP_EXPORT uint64_t bloodplayer_media_recoveries(uint64_t handle) {
  BpMedia *m = lookup(handle);
  return m ? (uint64_t)m->recoveries : 0;
}

const char *bp_media_path(uint64_t handle) {
  BpMedia *m = lookup(handle);
  return m ? m->path : NULL;
}

BP_EXPORT uint64_t bloodplayer_media_hw_backend(uint64_t handle) {
  BpMedia *m = lookup(handle);
  return (m && m->hw_active) ? (uint64_t)m->hw_backend : 0;
}
