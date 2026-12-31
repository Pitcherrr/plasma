// Present the media host's current frame into the Wayland window's shm buffer.
#include "bp_internal.h"

BP_EXPORT uint64_t bloodplayer_present(uint64_t media, uint64_t mode, const uint64_t *ui,
                                       uint64_t ui_len, uint64_t *out, uint64_t out_len) {
  (void)out_len;
  bp_clear_error();
  // ui (optional): [playing, position_ns, duration_ns, speed_milli, ui_scale_milli,
  //                 volume_milli, auto_hide_ms, audio_on, config_saved].
  bp_window_set_ui(ui, ui_len);
  BpWindowBuffer buf;
  if (bp_window_acquire(&buf) != 0) return 1;
  uint64_t rect[6] = {0};
  uint64_t sws_us = 0;
  if (bp_media_render_current(media, buf.data, buf.stride, buf.width, buf.height, (int)mode,
                              rect, &sws_us) != 0) {
    return 1;
  }
  int x = (int)rect[0], y = (int)rect[1], w = (int)rect[2], h = (int)rect[3];
  size_t stride = (size_t)buf.stride;
  // Clear only the letterbox bars; the frame area was written directly by swscale.
  if (y > 0) memset(buf.data, 0, (size_t)y * stride);
  if (y + h < buf.height)
    memset(buf.data + (size_t)(y + h) * stride, 0, (size_t)(buf.height - y - h) * stride);
  for (int row = y; row < y + h; row++) {
    uint8_t *rp = buf.data + (size_t)row * stride;
    if (x > 0) memset(rp, 0, (size_t)x * 4);
    if (x + w < buf.width)
      memset(rp + (size_t)(x + w) * 4, 0, (size_t)(buf.width - x - w) * 4);
  }
  // Overlay controls are drawn after the video so they blend over the frame and bars.
  bp_window_draw_ui(buf.data, buf.stride, buf.width, buf.height);
  uint64_t commit_age = 0;
  int reused = 0;
  bp_window_commit(buf.index, &commit_age, &reused);
  out[0] = (uint64_t)buf.width;
  out[1] = (uint64_t)buf.height;
  out[2] = (uint64_t)x;
  out[3] = (uint64_t)y;
  out[4] = (uint64_t)w;
  out[5] = (uint64_t)h;
  out[6] = commit_age;
  out[7] = sws_us;
  return 0;
}
