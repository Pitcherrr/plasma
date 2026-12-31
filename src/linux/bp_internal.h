// Shared internals for the bloodplayer Linux host (Wayland + FFmpeg).
#ifndef BP_INTERNAL_H
#define BP_INTERNAL_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <libavutil/frame.h>

#define BP_EXPORT __attribute__((visibility("default")))

// Error text for the most recent failed host call, read by bloodplayer_last_error.
void bp_set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void bp_clear_error(void);

// Monotonic clock in nanoseconds and nanoseconds since process boot.
uint64_t bp_mono_ns(void);
uint64_t bp_boot_ns(void);

// Copy a Blood byte slice into a malloc'd NUL-terminated string, or NULL (with error set).
char *bp_strdup_slice(const uint8_t *data, uint64_t len, const char *what);

// A pixel buffer borrowed from the presentation window's shm pool.
typedef struct {
  int index;
  int width;
  int height;
  int stride;
  uint8_t *data;
} BpWindowBuffer;

// Window lifecycle (bp_window.c). All return 0 on success.
int bp_window_open(const char *title, int width, int height, int fullscreen);
void bp_window_close(void);
int bp_window_width(void);
int bp_window_height(void);
int bp_window_ready(void);
void bp_window_set_title(const char *title);
void bp_window_set_fullscreen(int on);
uint64_t bp_window_poll(int64_t watch_fd, int64_t timeout_ms);
uint64_t bp_window_next_event(uint64_t *out);
int bp_window_acquire(BpWindowBuffer *out);
void bp_window_commit(int buffer_index, uint64_t *commit_age_ns, int *reused);

// Media accessors (bp_media.c).
int bp_media_render_current(uint64_t handle, uint8_t *dst, int dst_stride, int win_w,
                            int win_h, int mode, uint64_t rect[6], uint64_t *sws_us);

// Playback overlay controls (bp_window.c / bp_ui.c).
void bp_window_set_ui(const uint64_t *ui, uint64_t ui_len);
void bp_window_draw_ui(uint8_t *buf, int stride, int width, int height);
// Returns 1 and points *pixels at a premultiplied RGBA overlay strip when controls are visible.
int bp_window_ui_overlay(uint8_t **pixels, int *width, int *height, int *stride);

// Wayland linux-dmabuf presentation slots (bp_window.c).
int bp_window_dmabuf_supported(uint32_t format, uint64_t modifier);
int bp_window_dmabuf_slot_free(int slot);
void bp_window_dmabuf_reset(int slot);
int bp_window_commit_dmabuf(int slot, int fd, uint32_t offset, uint32_t stride, int width,
                            int height, uint32_t format, uint64_t modifier,
                            uint64_t *commit_age);
int bp_media_has_frame(uint64_t handle);
AVFrame *bp_media_current_frame(uint64_t handle);
// Path of an open media handle (for the audio worker's own demuxer), or NULL.
const char *bp_media_path(uint64_t handle);

// Audio output (bp_audio.c). The exported bloodplayer_audio_* entry points live there; this
// internal hook lets media_close stop an active stream before freeing its slot.
void bp_audio_stop_for_media(uint64_t handle);
// Resolve the FFmpeg stream index of the nth audio track (0-based), or -1.
int bp_media_audio_stream(uint64_t handle, int ordinal);
// Resolve the FFmpeg stream index of the nth subtitle track (0-based), or -1.
int bp_media_sub_stream(uint64_t handle, int ordinal);

#endif
