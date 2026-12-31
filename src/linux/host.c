// Shared native host utilities: monotonic clock, error channel, slice helpers.
#include "bp_internal.h"

#include <libavutil/log.h>
#include <stdarg.h>

static uint64_t g_boot_ns = 0;
static char g_error[512] = {0};

static uint64_t mono_raw(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

__attribute__((constructor)) static void bp_constructor(void) {
  g_boot_ns = mono_raw();
  // Keep stderr clean for the JSON protocol: FFmpeg diagnostics only surface through
  // last_error unless the user opts into verbose logging.
  if (!getenv("BLOODPLAYER_FFMPEG_LOG")) av_log_set_level(AV_LOG_ERROR);
}

uint64_t bp_mono_ns(void) { return mono_raw(); }

uint64_t bp_boot_ns(void) { return g_boot_ns; }

void bp_set_error(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(g_error, sizeof(g_error), fmt, ap);
  va_end(ap);
}

void bp_clear_error(void) { g_error[0] = '\0'; }

char *bp_strdup_slice(const uint8_t *data, uint64_t len, const char *what) {
  if (!data || len == 0) {
    bp_set_error("%s is empty", what);
    return NULL;
  }
  if (len > (1u << 20)) {
    bp_set_error("%s is too long", what);
    return NULL;
  }
  char *s = malloc((size_t)len + 1);
  if (!s) {
    bp_set_error("out of memory");
    return NULL;
  }
  memcpy(s, data, (size_t)len);
  s[len] = '\0';
  return s;
}

// --- Exported time and error helpers -------------------------------------------------

BP_EXPORT uint64_t bloodplayer_boot_ns(void) { return g_boot_ns; }
BP_EXPORT uint64_t bloodplayer_now_ns(void) { return mono_raw(); }

BP_EXPORT uint64_t bloodplayer_last_error(uint8_t *out, uint64_t cap) {
  size_t len = strlen(g_error);
  if (len > cap) len = (size_t)cap;
  if (out && cap) memcpy(out, g_error, len);
  return (uint64_t)len;
}
