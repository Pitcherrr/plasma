// Native Wayland presentation window: xdg-shell toplevel backed by wl_shm buffers.
// No toolkit, no EGL, no GPU dependency; presentation-time feedback is optional.
#include "bp_internal.h"
#include "bp_ui.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include <drm_fourcc.h>
#include "protocol/cursor-shape-v1-client-protocol.h"
#include "protocol/linux-dmabuf-v1-client-protocol.h"
#include "protocol/presentation-time-client-protocol.h"
#include "protocol/xdg-shell-client-protocol.h"

#define BP_MAX_BUFFERS 4
#define BP_MAX_EVENTS 256

typedef struct {
  struct wl_buffer *buffer;
  uint8_t *data;
  size_t size;
  int width, height, stride;
  bool busy;
} BpBuffer;

typedef struct {
  uint64_t type, a, b, c;
} BpEvent;

typedef struct {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct xdg_wm_base *wm_base;
  struct wl_seat *seat;
  struct wl_keyboard *keyboard;
  struct wl_pointer *pointer;
  struct wp_cursor_shape_manager_v1 *cursor_shape_manager;
  struct wp_cursor_shape_device_v1 *cursor_shape_device;
  struct wl_surface *cursor_surface;
  struct wl_buffer *cursor_buffer;
  uint8_t *cursor_data;
  size_t cursor_size;
  int pointer_inside;
  int cursor_hidden; // fullscreen: pointer cursor hidden with the auto-hidden controller
  double pointer_x, pointer_y;
  uint32_t pointer_serial;
  uint64_t pointer_last_activity_ns;
  int hover_control; // BP_UI_HIT_* over a control, else 0
  int dragging;
  double drag_frac;
  int menu_open;  // speed list pop-up visible
  int menu_hover; // BP_UI_SPEEDS index under the pointer, or -1
  int settings_open;  // settings panel visible
  int settings_hover; // BP_UI_SETTINGS_HIT_* under the pointer (0 none, 1 panel)
  int vol_dragging;   // dragging the main-bar volume slider
  int vol_open;       // volume slider revealed (hovering the speaker icon or using the slider)
  double vol_drag_frac;
  int ctx_open;       // compact right-click context menu visible
  int ctx_hover;      // BP_UI_CTX_* under the pointer (or -1)
  double ctx_x, ctx_y; // anchor point where the context menu was requested
  int mods_shift;     // shift modifier state (shift+wheel = seek)
  double wheel_vert_acc, wheel_horiz_acc;
  struct wl_data_device_manager *data_device_manager;
  uint32_t data_device_manager_version;
  struct wl_data_device *data_device;
  struct wl_data_offer *dnd_offer;     // offer for a drag currently over the window
  struct wl_data_offer *pending_offer; // offer from data_offer before enter/selection
  int dnd_has_uri, dnd_has_plain;
  char *pending_drop;
  int play_down;      // pressing the play fluid button (click = play/pause, hold/drag = pull)
  int play_drag;      // moved beyond the click threshold while pressing play
  double play_down_x, play_down_y;
  uint64_t play_down_ns;
  uint64_t ui_playing, ui_pos_ns, ui_duration_ns, ui_speed_milli;
  uint64_t ui_scale_milli, ui_volume_milli, ui_hide_ms, ui_audio_on, ui_saved, ui_muted;
  int ui_live; // live stream without duration: still draw controls
  int ui_audio_only; // audio-only media: always show controls on the ink backdrop
  uint64_t ui_scaler, ui_zoom, ui_sub_scale_pct, ui_sub_pos_pct, ui_audio_lang, ui_sub_lang;
  uint64_t ui_hide_ns; // controls auto-hide delay in ns (default 2.5 s)
  BpUiLayout ui_layout;
  struct wl_output *outputs[8];
  int output_count;
  int screen_w, screen_h;
  int want_dmabuf;
  struct zwp_linux_dmabuf_v1 *linux_dmabuf;
  uint32_t dm_fmt[512];
  uint64_t dm_mod[512];
  int dm_count;
  struct {
    struct wl_buffer *buffer;
    int busy;
    int width, height;
    uint32_t format, stride, offset;
    uint64_t modifier;
  } dslots[4];
  uint8_t *ui_overlay_buf;
  size_t ui_overlay_cap;
  struct wp_presentation *presentation;
  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *toplevel;
  BpBuffer buffers[BP_MAX_BUFFERS];
  int width, height;
  bool configured;
  bool closed;
  bool fullscreen;
  bool connected;
  char title[256];
  BpEvent events[BP_MAX_EVENTS];
  int ev_head, ev_tail;
  uint32_t pres_clock_id;
  uint64_t presented_count;
  uint64_t last_presented_age_ns;
  uint64_t last_commit_age_ns;
  uint64_t commits;
} BpWindow;

static BpWindow g_win = {.pres_clock_id = CLOCK_MONOTONIC};
static const struct wl_pointer_listener pointer_listener;

static void win_push(uint64_t type, uint64_t a, uint64_t b, uint64_t c) {
  int next = (g_win.ev_tail + 1) % BP_MAX_EVENTS;
  if (next == g_win.ev_head) return; // queue full: drop oldest? drop newest is fine
  g_win.events[g_win.ev_tail] = (BpEvent){type, a, b, c};
  g_win.ev_tail = next;
}

// --- presentation-time ----------------------------------------------------------------

static void feedback_sync_output(void *data, struct wp_presentation_feedback *fb,
                                 struct wl_output *output) {
  (void)data;
  (void)fb;
  (void)output;
}

static void feedback_presented(void *data, struct wp_presentation_feedback *fb,
                               uint32_t tv_sec_hi, uint32_t tv_sec_lo, uint32_t tv_nsec,
                               uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo,
                               uint32_t flags) {
  (void)data;
  uint64_t sec = ((uint64_t)tv_sec_hi << 32) | tv_sec_lo;
  uint64_t pts = sec * 1000000000ull + tv_nsec;
  uint64_t age = bp_mono_ns() - bp_boot_ns();
  struct timespec now_ts;
  if (clock_gettime((clockid_t)g_win.pres_clock_id, &now_ts) == 0) {
    uint64_t now_clock = (uint64_t)now_ts.tv_sec * 1000000000ull + (uint64_t)now_ts.tv_nsec;
    uint64_t now_age = age;
    if (now_clock >= pts)
      age = now_age - (now_clock - pts);
    else
      age = now_age + (pts - now_clock);
  }
  g_win.presented_count++;
  g_win.last_presented_age_ns = age;
  win_push(5, age, flags, ((uint64_t)seq_hi << 32) | seq_lo);
  (void)refresh;
  wp_presentation_feedback_destroy(fb);
}

static void feedback_discarded(void *data, struct wp_presentation_feedback *fb) {
  (void)data;
  win_push(6, bp_mono_ns() - bp_boot_ns(), 0, 0);
  wp_presentation_feedback_destroy(fb);
}

static const struct wp_presentation_feedback_listener feedback_listener = {
    .sync_output = feedback_sync_output,
    .presented = feedback_presented,
    .discarded = feedback_discarded,
};

static void presentation_clock_id(void *data, struct wp_presentation *pres,
                                  uint32_t clock_id) {
  (void)data;
  (void)pres;
  g_win.pres_clock_id = clock_id;
}

static const struct wp_presentation_listener presentation_listener = {
    .clock_id = presentation_clock_id,
};

// --- buffer release -------------------------------------------------------------------

static void buffer_release(void *data, struct wl_buffer *buffer) {
  (void)buffer;
  BpBuffer *b = data;
  b->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {.release = buffer_release};

// --- xdg-shell ------------------------------------------------------------------------

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = {.ping = wm_ping};

static void xdg_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
  (void)data;
  xdg_surface_ack_configure(xs, serial);
  g_win.configured = true;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                               struct wl_array *states) {
  (void)data;
  (void)tl;
  bool fs = false;
  uint32_t *s;
  wl_array_for_each(s, states) {
    if (*s == XDG_TOPLEVEL_STATE_FULLSCREEN) fs = true;
  }
  g_win.fullscreen = fs;
  if (w > 0 && h > 0 && (w != g_win.width || h != g_win.height)) {
    g_win.width = w;
    g_win.height = h;
    win_push(2, (uint64_t)w, (uint64_t)h, 0);
  }
}

static void toplevel_close(void *data, struct xdg_toplevel *tl) {
  (void)data;
  (void)tl;
  g_win.closed = true;
  win_push(3, 0, 0, 0);
}

static void toplevel_configure_bounds(void *data, struct xdg_toplevel *tl, int32_t w,
                                      int32_t h) {
  (void)data;
  (void)tl;
  (void)w;
  (void)h;
}

static void toplevel_wm_capabilities(void *data, struct xdg_toplevel *tl,
                                     struct wl_array *caps) {
  (void)data;
  (void)tl;
  (void)caps;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_capabilities,
};

// --- seat / keyboard ------------------------------------------------------------------

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format, int32_t fd,
                      uint32_t size) {
  (void)data;
  (void)kb;
  (void)format;
  (void)size;
  if (fd >= 0) close(fd);
}

static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface, struct wl_array *keys) {
  (void)data;
  (void)kb;
  (void)serial;
  (void)surface;
  (void)keys;
}

static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface) {
  (void)data;
  (void)kb;
  (void)serial;
  (void)surface;
}

static int pointer_update_hover(void);

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time,
                   uint32_t key, uint32_t state) {
  (void)data;
  (void)kb;
  (void)serial;
  int pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
  if (pressed && key == 1 && g_win.ctx_open) { // KEY_ESC closes the context menu
    g_win.ctx_open = 0;
    g_win.ctx_hover = -1;
    if (g_win.pointer_inside) pointer_update_hover();
    win_push(12, 0, 0, 0);
    return;
  }
  if (pressed && key == 1 && g_win.settings_open) { // KEY_ESC closes the settings panel
    g_win.settings_open = 0;
    g_win.settings_hover = 0;
    pointer_update_hover();
    win_push(12, 0, 0, 0);
    return;
  }
  if (pressed && key == 1 && g_win.menu_open) { // KEY_ESC closes the speed list
    g_win.menu_open = 0;
    g_win.menu_hover = -1;
    pointer_update_hover();
    win_push(12, 0, 0, 0);
    return;
  }
  win_push(1, key, pressed ? 1 : 0, time);
}

static void kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                         uint32_t mods_depressed, uint32_t mods_latched,
                         uint32_t mods_locked, uint32_t group) {
  (void)data;
  (void)kb;
  (void)serial;
  g_win.mods_shift = (mods_depressed & 1u) != 0; // WL_MODIFIER_SHIFT
  (void)mods_latched;
  (void)mods_locked;
  (void)group;
}

static void kb_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
  (void)data;
  (void)kb;
  (void)rate;
  (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
    .keymap = kb_keymap,
    .enter = kb_enter,
    .leave = kb_leave,
    .key = kb_key,
    .modifiers = kb_modifiers,
    .repeat_info = kb_repeat_info,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
  (void)data;
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !g_win.keyboard) {
    g_win.keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(g_win.keyboard, &keyboard_listener, NULL);
  } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && g_win.keyboard) {
    wl_keyboard_release(g_win.keyboard);
    g_win.keyboard = NULL;
  }
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g_win.pointer) {
    g_win.pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(g_win.pointer, &pointer_listener, NULL);
    if (g_win.cursor_shape_manager) {
      g_win.cursor_shape_device =
          wp_cursor_shape_manager_v1_get_pointer(g_win.cursor_shape_manager, g_win.pointer);
    }
  } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && g_win.pointer) {
    if (g_win.cursor_shape_device) {
      wp_cursor_shape_device_v1_destroy(g_win.cursor_shape_device);
      g_win.cursor_shape_device = NULL;
    }
    wl_pointer_release(g_win.pointer);
    g_win.pointer = NULL;
  }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
  (void)data;
  (void)seat;
  (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

// --- pointer, cursor and playback controls --------------------------------------------

static int ui_visible_now(void) {
  if (g_win.ui_duration_ns == 0 && !g_win.ui_live && !g_win.ui_audio_only) return 0;
  if (g_win.ui_audio_only) return 1;
  if (g_win.menu_open || g_win.settings_open || g_win.ctx_open) return 1;
  if (g_win.dragging || g_win.vol_dragging || g_win.hover_control != 0 ||
      g_win.settings_hover >= 2)
    return 1;
  if (!g_win.ui_playing) return 1;
  if (g_win.pointer_inside) {
    uint64_t now = bp_mono_ns();
    uint64_t hide_ns = g_win.ui_hide_ns ? g_win.ui_hide_ns : 2500000000ull;
    if (now - g_win.pointer_last_activity_ns < hide_ns) return 1;
  }
  return 0;
}

static void ui_refresh_layout(void) {
  BpUiLayout old = g_win.ui_layout;
  g_win.ui_layout = bp_ui_layout(g_win.width, g_win.height, g_win.ui_duration_ns,
                                 (uint32_t)g_win.ui_speed_milli);
  (void)old;
}

static void pointer_update_cursor(uint32_t serial) {
  if (!g_win.pointer) return;
  // Fullscreen auto-hide: when the controller has faded out, hide the pointer cursor too.
  if (g_win.fullscreen && !ui_visible_now()) {
    wl_pointer_set_cursor(g_win.pointer, serial, NULL, 0, 0);
    g_win.cursor_hidden = 1;
    return;
  }
  g_win.cursor_hidden = 0;
  if (g_win.cursor_shape_device) {
    int clickable = g_win.hover_control != 0 || g_win.dragging || g_win.vol_dragging ||
                    (g_win.ctx_open && g_win.ctx_hover >= 0) ||
                    (g_win.settings_open && g_win.settings_hover >= 2);
    uint32_t shape = clickable ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER
                               : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    wp_cursor_shape_device_v1_set_shape(g_win.cursor_shape_device, serial, shape);
  } else if (g_win.cursor_surface && g_win.cursor_buffer) {
    wl_pointer_set_cursor(g_win.pointer, serial, g_win.cursor_surface, 1, 1);
  }
}

static void pointer_set_position(double x, double y) {
  g_win.pointer_x = x;
  g_win.pointer_y = y;
  g_win.pointer_last_activity_ns = bp_mono_ns();
}

// Recomputes hover_control/menu_hover from the pointer position; returns 1 when either
// changed so callers know to request a repaint (moving between rows keeps hover_control at
// BP_UI_HIT_SPEED_ITEM but changes menu_hover).
static int pointer_update_hover(void) {
  int old_hover = g_win.hover_control, old_item = g_win.menu_hover;
  int old_settings = g_win.settings_hover, old_vol = g_win.vol_open;
  int old_ctx = g_win.ctx_hover;
  double frac = 0.0;
  int hit = bp_ui_hit(&g_win.ui_layout, g_win.pointer_x, g_win.pointer_y, &frac);
  if (g_win.ctx_open) {
    BpUiContext C = bp_ui_context(&g_win.ui_layout, g_win.ctx_x, g_win.ctx_y);
    g_win.hover_control = 0;
    g_win.menu_hover = -1;
    g_win.settings_hover = 0;
    g_win.vol_open = 0;
    g_win.ctx_hover = bp_ui_context_item_at(&C, g_win.pointer_x, g_win.pointer_y);
  } else if (g_win.settings_open) {
    g_win.menu_hover = -1;
    g_win.vol_open = 0;
    g_win.settings_hover =
        bp_ui_settings_hit(&g_win.ui_layout, g_win.pointer_x, g_win.pointer_y);
    g_win.hover_control = 0;
  } else if (g_win.menu_open) {
    g_win.settings_hover = 0;
    g_win.vol_open = 0;
    g_win.menu_hover =
        bp_ui_menu_item_at(&g_win.ui_layout, g_win.pointer_x, g_win.pointer_y);
    if (g_win.menu_hover >= 0)
      g_win.hover_control = BP_UI_HIT_SPEED_ITEM;
    else if (hit == BP_UI_HIT_SPEED)
      g_win.hover_control = BP_UI_HIT_SPEED;
    else
      g_win.hover_control = 0;
  } else {
    g_win.menu_hover = -1;
    g_win.settings_hover = 0;
    g_win.ctx_hover = -1;
    // The volume flyout opens when the speaker icon is hovered and stays open while the
    // pointer moves onto the slider, drags it, or hovers within a padded margin around the
    // flyout + speaker (so it doesn't vanish at the exact edge). Moving onto another control
    // or farther away closes it.
    int on_other_control = (hit == BP_UI_HIT_SPEED || hit == BP_UI_HIT_SETTINGS ||
                            hit == BP_UI_HIT_PLAY || hit == BP_UI_HIT_TIMELINE);
    if (hit == BP_UI_HIT_MUTE) {
      g_win.vol_open = 1;
    } else if (g_win.vol_open &&
               (hit == BP_UI_HIT_VOLUME ||
                (!on_other_control &&
                 bp_ui_volume_hover_zone(&g_win.ui_layout, g_win.pointer_x, g_win.pointer_y)))) {
      g_win.vol_open = 1;
    } else {
      g_win.vol_open = 0;
    }
    int allow_volume = g_win.vol_open && hit == BP_UI_HIT_VOLUME;
    g_win.hover_control = (hit == BP_UI_HIT_PLAY || hit == BP_UI_HIT_TIMELINE ||
                           hit == BP_UI_HIT_SPEED || hit == BP_UI_HIT_SETTINGS ||
                           hit == BP_UI_HIT_MUTE || allow_volume)
                              ? hit
                              : 0;
  }
  return g_win.hover_control != old_hover || g_win.menu_hover != old_item ||
         g_win.settings_hover != old_settings || g_win.vol_open != old_vol ||
         g_win.ctx_hover != old_ctx;
}

static uint64_t frac_ppm(double f) {
  if (f < 0.0) f = 0.0;
  if (f > 1.0) f = 1.0;
  return (uint64_t)(f * 1000000.0 + 0.5);
}

static void pointer_handle_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                                 struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
  (void)data;
  (void)pointer;
  (void)surface;
  int was_visible = ui_visible_now();
  g_win.pointer_inside = 1;
  g_win.pointer_serial = serial;
  pointer_set_position(wl_fixed_to_double(sx), wl_fixed_to_double(sy));
  int hover_changed = pointer_update_hover();
  pointer_update_cursor(serial);
  if (ui_visible_now() != was_visible || hover_changed) win_push(12, 0, 0, 0);
}

static void pointer_handle_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
                                 struct wl_surface *surface) {
  (void)data;
  (void)pointer;
  (void)serial;
  (void)surface;
  int was_visible = ui_visible_now();
  int old_hover = g_win.hover_control;
  g_win.pointer_inside = 0;
  g_win.hover_control = 0;
  g_win.vol_open = 0;
  int had_ctx = g_win.ctx_open;
  g_win.ctx_open = 0;
  g_win.ctx_hover = -1;
  int had_menu = g_win.menu_open;
  g_win.menu_open = 0;
  g_win.menu_hover = -1;
  int had_settings = g_win.settings_open;
  g_win.settings_open = 0;
  g_win.settings_hover = 0;
  if (had_menu || had_settings || had_ctx) win_push(12, 0, 0, 0);
  if (g_win.vol_dragging) {
    uint64_t ppm = frac_ppm(g_win.vol_drag_frac);
    g_win.vol_dragging = 0;
    win_push(16, ppm, 0, 0);
  }
  if (g_win.play_down) {
    g_win.play_down = 0;
    g_win.play_drag = 0;
    bp_ui_play_release();
  }
  if (g_win.dragging) {
    uint64_t ppm = frac_ppm(g_win.drag_frac);
    g_win.dragging = 0;
    win_push(10, ppm, 0, 0);
  }
  if (ui_visible_now() != was_visible || old_hover != 0) win_push(12, 0, 0, 0);
}

static void pointer_handle_motion(void *data, struct wl_pointer *pointer, uint32_t time,
                                  wl_fixed_t sx, wl_fixed_t sy) {
  (void)data;
  (void)pointer;
  (void)time;
  double x = wl_fixed_to_double(sx), y = wl_fixed_to_double(sy);
  int was_visible = ui_visible_now();
  int hover_changed = 0;
  pointer_set_position(x, y);
  if (g_win.vol_dragging) {
    double f = bp_ui_volume_fraction(&g_win.ui_layout, x, y);
    g_win.vol_drag_frac = f;
    win_push(15, frac_ppm(f), 0, 0);
  } else if (g_win.dragging) {
    double band = (g_win.ui_layout.track_w > 0) ? g_win.ui_layout.track_w : 1.0;
    double f = (x - g_win.ui_layout.track_x) / band;
    if (f < 0.0) f = 0.0;
    if (f > 1.0) f = 1.0;
    g_win.drag_frac = f;
    win_push(9, frac_ppm(f), 0, 0);
  } else if (g_win.play_down) {
    // Holding the play button pulls the blood blob toward the pointer.
    double r = g_win.ui_layout.btn_r > 0 ? (double)g_win.ui_layout.btn_r : 1.0;
    double ndx = (x - (double)g_win.ui_layout.btn_cx) / r;
    double ndy = (y - (double)g_win.ui_layout.btn_cy) / r;
    bp_ui_play_move(ndx, ndy);
    double mdx = x - g_win.play_down_x, mdy = y - g_win.play_down_y;
    if (sqrt(mdx * mdx + mdy * mdy) > 0.35 * r) g_win.play_drag = 1;
  } else {
    hover_changed = pointer_update_hover();
  }
  if (ui_visible_now() != was_visible || hover_changed) {
    pointer_update_cursor(g_win.pointer_serial);
    win_push(12, 0, 0, 0);
  }
}

static void pointer_handle_button(void *data, struct wl_pointer *pointer, uint32_t serial,
                                  uint32_t time, uint32_t button, uint32_t state) {
  (void)data;
  (void)pointer;
  (void)time;
  if (button == 0x111) { // BTN_RIGHT: compact context menu at the pointer
    if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;
    if (g_win.ctx_open) {
      g_win.ctx_open = 0;
      g_win.ctx_hover = -1;
    } else {
      g_win.settings_open = 0;
      g_win.settings_hover = 0;
      g_win.menu_open = 0;
      g_win.menu_hover = -1;
      g_win.ctx_open = 1;
      g_win.ctx_x = g_win.pointer_x;
      g_win.ctx_y = g_win.pointer_y;
      g_win.ctx_hover = -1;
    }
    pointer_update_hover();
    pointer_update_cursor(serial);
    win_push(12, 0, 0, 0);
    return;
  }
  if (button != 0x110) return; // BTN_LEFT
  if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
    double frac = 0.0;
    if (g_win.ctx_open) {
      BpUiContext C = bp_ui_context(&g_win.ui_layout, g_win.ctx_x, g_win.ctx_y);
      int item = bp_ui_context_item_at(&C, g_win.pointer_x, g_win.pointer_y);
      g_win.ctx_open = 0;
      g_win.ctx_hover = -1;
      pointer_update_hover();
      pointer_update_cursor(serial);
      if (item >= 0) win_push(21, (uint64_t)item, 0, 0);
      win_push(12, 0, 0, 0);
      return;
    }
    if (g_win.settings_open) {
      int act = bp_ui_settings_hit(&g_win.ui_layout, g_win.pointer_x, g_win.pointer_y);
      if (act >= BP_UI_SETTINGS_HIT_UI_MINUS && act <= BP_UI_SETTINGS_HIT_HIDE_PLUS) {
        // Value buttons: session applies the change, saves config and repaints (event 14).
        win_push(14, (uint64_t)act, 0, 0);
        return;
      }
      if (act == BP_UI_SETTINGS_HIT_PANEL) return; // clicks inside the panel are swallowed
      // CLOSE or a click outside the panel closes it (and does not toggle playback).
      g_win.settings_open = 0;
      g_win.settings_hover = 0;
      pointer_update_hover();
      pointer_update_cursor(serial);
      win_push(12, 0, 0, 0);
      return;
    }
    if (g_win.menu_open) {
      int item = bp_ui_menu_item_at(&g_win.ui_layout, g_win.pointer_x, g_win.pointer_y);
      g_win.menu_open = 0;
      g_win.menu_hover = -1;
      pointer_update_hover();
      pointer_update_cursor(serial);
      if (item >= 0) win_push(11, BP_UI_SPEEDS[item], 0, 0);
      win_push(12, 0, 0, 0);
      return;
    }
    int hit = bp_ui_hit(&g_win.ui_layout, g_win.pointer_x, g_win.pointer_y, &frac);
    if (hit == BP_UI_HIT_TIMELINE) {
      g_win.dragging = 1;
      g_win.drag_frac = frac;
      g_win.hover_control = BP_UI_HIT_TIMELINE;
      pointer_update_cursor(serial);
      win_push(8, frac_ppm(frac), 0, 0);
    } else if (hit == BP_UI_HIT_VOLUME && g_win.vol_open) {
      g_win.vol_dragging = 1;
      g_win.vol_drag_frac = frac;
      g_win.hover_control = BP_UI_HIT_VOLUME;
      pointer_update_cursor(serial);
      win_push(15, frac_ppm(frac), 0, 0);
    } else if (hit == BP_UI_HIT_MUTE) {
      win_push(17, 0, 0, 0);
    } else if (hit == BP_UI_HIT_SPEED) {
      g_win.menu_open = 1;
      g_win.menu_hover = -1;
      g_win.settings_open = 0;
      g_win.settings_hover = 0;
      pointer_update_hover();
      pointer_update_cursor(serial);
      win_push(12, 0, 0, 0);
    } else if (hit == BP_UI_HIT_SETTINGS) {
      g_win.settings_open = 1;
      g_win.settings_hover = 0;
      g_win.menu_open = 0;
      g_win.menu_hover = -1;
      pointer_update_hover();
      pointer_update_cursor(serial);
      win_push(12, 0, 0, 0);
    } else if (hit == BP_UI_HIT_PLAY) {
      // Press splashes the blood fluid and grabs it; a short release without dragging
      // toggles play/pause, while holding/dragging pulls the blob and does not toggle.
      double r = g_win.ui_layout.btn_r > 0 ? (double)g_win.ui_layout.btn_r : 1.0;
      double ndx = (g_win.pointer_x - (double)g_win.ui_layout.btn_cx) / r;
      double ndy = (g_win.pointer_y - (double)g_win.ui_layout.btn_cy) / r;
      g_win.play_down = 1;
      g_win.play_drag = 0;
      g_win.play_down_x = g_win.pointer_x;
      g_win.play_down_y = g_win.pointer_y;
      g_win.play_down_ns = bp_mono_ns();
      g_win.hover_control = BP_UI_HIT_PLAY;
      pointer_update_cursor(serial);
      bp_ui_play_press(ndx, ndy);
      win_push(12, 0, 0, 0);
    } else {
      // A click on the video area toggles playback.
      win_push(7, 0, 0, 0);
    }
  } else if (state == WL_POINTER_BUTTON_STATE_RELEASED) {
    if (g_win.vol_dragging) {
      double f = g_win.vol_drag_frac;
      g_win.vol_dragging = 0;
      win_push(16, frac_ppm(f), 0, 0);
      pointer_update_hover();
      pointer_update_cursor(serial);
      win_push(12, 0, 0, 0);
    }
    if (g_win.dragging) {
      double f = g_win.drag_frac;
      g_win.dragging = 0;
      win_push(10, frac_ppm(f), 0, 0);
      pointer_update_hover();
      pointer_update_cursor(serial);
      win_push(12, 0, 0, 0);
    }
    if (g_win.play_down) {
      uint64_t held_ns = bp_mono_ns() - g_win.play_down_ns;
      int dragged = g_win.play_drag;
      g_win.play_down = 0;
      g_win.play_drag = 0;
      bp_ui_play_release();
      pointer_update_hover();
      pointer_update_cursor(serial);
      // A short click toggles play/pause; a hold (>350 ms) or drag only pulls the blood.
      if (!dragged && held_ns < 350000000ull) win_push(7, 0, 0, 0);
      win_push(12, 0, 0, 0);
    }
  }
}

static void pointer_handle_axis(void *data, struct wl_pointer *pointer, uint32_t time,
                                uint32_t axis, wl_fixed_t value) {
  (void)data;
  (void)pointer;
  (void)time;
  double v = wl_fixed_to_double(value);
  if (v == 0.0) return;
  // One wheel notch is 15.0 in wl_fixed units (120/8); accumulate high-resolution deltas.
  const double notch = 15.0;
  if (axis == 0) {
    // Vertical wheel: plain = volume +/- (5% per notch), shift = seek +/- 5 s.
    g_win.wheel_vert_acc += v;
    while (g_win.wheel_vert_acc >= notch) {
      g_win.wheel_vert_acc -= notch;
      win_push(g_win.mods_shift ? 19 : 18, (uint64_t)-1, 0, 0);
    }
    while (g_win.wheel_vert_acc <= -notch) {
      g_win.wheel_vert_acc += notch;
      win_push(g_win.mods_shift ? 19 : 18, (uint64_t)1, 0, 0);
    }
  } else if (axis == 1) {
    // Horizontal wheel: seek +/- 5 s (scroll right = forward).
    g_win.wheel_horiz_acc += v;
    while (g_win.wheel_horiz_acc >= notch) {
      g_win.wheel_horiz_acc -= notch;
      win_push(19, (uint64_t)1, 0, 0);
    }
    while (g_win.wheel_horiz_acc <= -notch) {
      g_win.wheel_horiz_acc += notch;
      win_push(19, (uint64_t)-1, 0, 0);
    }
  }
}

static void pointer_handle_frame(void *data, struct wl_pointer *pointer) {
  (void)data;
  (void)pointer;
}

static void pointer_handle_axis_source(void *data, struct wl_pointer *pointer, uint32_t src) {
  (void)data;
  (void)pointer;
  (void)src;
}

static void pointer_handle_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time,
                                     uint32_t axis) {
  (void)data;
  (void)pointer;
  (void)time;
  (void)axis;
}

static void pointer_handle_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis,
                                         int32_t discrete) {
  (void)data;
  (void)pointer;
  (void)axis;
  (void)discrete;
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = pointer_handle_enter,
    .leave = pointer_handle_leave,
    .motion = pointer_handle_motion,
    .button = pointer_handle_button,
    .axis = pointer_handle_axis,
    .frame = pointer_handle_frame,
    .axis_source = pointer_handle_axis_source,
    .axis_stop = pointer_handle_axis_stop,
    .axis_discrete = pointer_handle_axis_discrete,
};

// Fallback arrow cursor for compositors without cursor-shape-v1.
static int create_cursor_fallback(void) {
  if (g_win.cursor_surface || !g_win.compositor || !g_win.shm) return 0;
  const int w = 24, h = 24, stride = w * 4;
  size_t size = (size_t)stride * (size_t)h;
  int fd = memfd_create("bloodplayer-cursor", MFD_CLOEXEC);
  if (fd < 0) return -1;
  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return -1;
  }
  uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    close(fd);
    return -1;
  }
  memset(data, 0, size);
  static const uint8_t arrow[12] = {0x80, 0xC0, 0xE0, 0xF0, 0xF8, 0xFC,
                                    0xFE, 0xFF, 0xF8, 0xD8, 0x8C, 0x04};
  // Black outline first, then white arrow scaled 2x from an 8x12 bitmap.
  for (int pass = 0; pass < 2; pass++) {
    int off = pass == 0 ? 0 : 1;
    for (int row = 0; row < 12; row++) {
      for (int col = 0; col < 8; col++) {
        if (!(arrow[row] & (1u << (7 - col)))) continue;
        for (int oy = 0; oy < 2; oy++) {
          for (int ox = 0; ox < 2; ox++) {
            int px = col * 2 + ox + off, py = row * 2 + oy + off;
            if (px >= w || py >= h) continue;
            uint8_t *p = data + (size_t)py * stride + (size_t)px * 4;
            if (pass == 0) {
              p[0] = 0;
              p[1] = 0;
              p[2] = 0;
              p[3] = 255;
            } else {
              p[0] = 255;
              p[1] = 255;
              p[2] = 255;
              p[3] = 255;
            }
          }
        }
      }
    }
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(g_win.shm, fd, (int32_t)size);
  g_win.cursor_buffer =
      wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  if (!g_win.cursor_buffer) {
    munmap(data, size);
    return -1;
  }
  g_win.cursor_data = data;
  g_win.cursor_size = size;
  g_win.cursor_surface = wl_compositor_create_surface(g_win.compositor);
  wl_surface_attach(g_win.cursor_surface, g_win.cursor_buffer, 0, 0);
  wl_surface_damage(g_win.cursor_surface, 0, 0, w, h);
  wl_surface_commit(g_win.cursor_surface);
  return 0;
}

// --- outputs (used to fit large media windows onto the screen) -------------------------

static void output_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel, const char *make,
                            const char *model, int32_t transform) {
  (void)data; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)subpixel; (void)make;
  (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *o, uint32_t flags, int32_t width,
                        int32_t height, int32_t refresh) {
  (void)data; (void)o; (void)refresh;
  if (!(flags & WL_OUTPUT_MODE_CURRENT) || width <= 0 || height <= 0) return;
  // Fit to the smallest active output so a window is fully visible on every screen.
  if (g_win.screen_w == 0 || width < g_win.screen_w) g_win.screen_w = width;
  if (g_win.screen_h == 0 || height < g_win.screen_h) g_win.screen_h = height;
}

static void output_done(void *data, struct wl_output *o) { (void)data; (void)o; }
static void output_scale(void *data, struct wl_output *o, int32_t factor) {
  (void)data; (void)o; (void)factor;
}
static void output_name(void *data, struct wl_output *o, const char *name) {
  (void)data; (void)o; (void)name;
}
static void output_description(void *data, struct wl_output *o, const char *desc) {
  (void)data; (void)o; (void)desc;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

// --- linux-dmabuf ---------------------------------------------------------------------

static void dm_format(void *data, struct zwp_linux_dmabuf_v1 *dm, uint32_t format) {
  (void)data;
  (void)dm;
  // Legacy format event (v1/v2 or formats without explicit modifiers): mark implicit.
  for (int i = 0; i < g_win.dm_count; i++) {
    if (g_win.dm_fmt[i] == format) return;
  }
  if (g_win.dm_count < 512) {
    g_win.dm_fmt[g_win.dm_count] = format;
    g_win.dm_mod[g_win.dm_count] = DRM_FORMAT_MOD_INVALID;
    g_win.dm_count++;
  }
}

static void dm_modifier(void *data, struct zwp_linux_dmabuf_v1 *dm, uint32_t format,
                        uint32_t mod_hi, uint32_t mod_lo) {
  (void)data;
  (void)dm;
  uint64_t mod = ((uint64_t)mod_hi << 32) | mod_lo;
  for (int i = 0; i < g_win.dm_count; i++) {
    if (g_win.dm_fmt[i] == format && g_win.dm_mod[i] == mod) return;
  }
  if (g_win.dm_count < 512) {
    g_win.dm_fmt[g_win.dm_count] = format;
    g_win.dm_mod[g_win.dm_count] = mod;
    g_win.dm_count++;
  }
}

static const struct zwp_linux_dmabuf_v1_listener dmabuf_listener = {
    .format = dm_format,
    .modifier = dm_modifier,
};

static void dmabuf_release(void *data, struct wl_buffer *buffer) {
  (void)buffer;
  int *busy = data;
  *busy = 0;
}

static const struct wl_buffer_listener dmabuf_buffer_listener = {.release = dmabuf_release};

// --- drag-and-drop (wl_data_device_manager) -------------------------------------------

static const struct wl_data_device_listener dnd_device_listener;

static void dnd_setup_device(void) {
  if (g_win.data_device || !g_win.data_device_manager || !g_win.seat) return;
  g_win.data_device = wl_data_device_manager_get_data_device(g_win.data_device_manager, g_win.seat);
  wl_data_device_add_listener(g_win.data_device, &dnd_device_listener, NULL);
}

static void dnd_offer_offer(void *data, struct wl_data_offer *offer, const char *mime) {
  (void)data;
  (void)offer;
  if (!mime) return;
  if (strcasecmp(mime, "text/uri-list") == 0) g_win.dnd_has_uri = 1;
  else if (strncasecmp(mime, "text/plain", 10) == 0) g_win.dnd_has_plain = 1;
}

static void dnd_offer_source_actions(void *data, struct wl_data_offer *offer, uint32_t actions) {
  (void)data;
  (void)offer;
  (void)actions;
}

static void dnd_offer_action(void *data, struct wl_data_offer *offer, uint32_t action) {
  (void)data;
  (void)offer;
  (void)action;
}

static const struct wl_data_offer_listener dnd_offer_listener = {
    .offer = dnd_offer_offer,
    .source_actions = dnd_offer_source_actions,
    .action = dnd_offer_action,
};

static char *parse_drop_uri(const char *text) {
  if (!text) return NULL;
  const char *p = text;
  while (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t') p++;
  const char *e = p;
  while (*e && *e != '\r' && *e != '\n') e++;
  if (e == p) return NULL;
  char buf[4096];
  size_t n = (size_t)(e - p);
  if (n >= sizeof(buf)) n = sizeof(buf) - 1;
  memcpy(buf, p, n);
  buf[n] = '\0';
  char *path = buf;
  if (strncasecmp(path, "file://", 7) == 0) {
    path += 7;
    // file://host/path: skip authority (usually empty for file:///path).
    if (*path != '/') {
      char *slash = strchr(path, '/');
      if (!slash) return NULL;
      path = slash;
    }
  } else if (strstr(path, "://")) {
    return NULL; // only local files are opened via drop
  }
  char decoded[4096];
  size_t o = 0;
  for (size_t i = 0; path[i] && o + 1 < sizeof(decoded); i++) {
    if (path[i] == '%' && isxdigit((unsigned char)path[i + 1]) &&
        isxdigit((unsigned char)path[i + 2])) {
      char hex[3] = {path[i + 1], path[i + 2], 0};
      decoded[o++] = (char)strtol(hex, NULL, 16);
      i += 2;
    } else {
      decoded[o++] = path[i];
    }
  }
  decoded[o] = '\0';
  if (o == 0) return NULL;
  return strdup(decoded);
}

static void dnd_read_offer(struct wl_data_offer *offer, const char *mime, int is_uri) {
  if (!offer || !mime) return;
  int fds[2];
  if (pipe(fds) != 0) return;
  wl_data_offer_receive(offer, mime, fds[1]);
  close(fds[1]);
  char buf[8192];
  size_t used = 0;
  for (;;) {
    ssize_t r = read(fds[0], buf + used, sizeof(buf) - 1 - used);
    if (r > 0) {
      used += (size_t)r;
      if (used >= sizeof(buf) - 1) break;
    } else if (r < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  close(fds[0]);
  buf[used] = '\0';
  char *path = NULL;
  if (is_uri) {
    path = parse_drop_uri(buf);
  } else {
    // text/plain: trim trailing newline; accept only absolute paths.
    size_t n = used;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) n--;
    buf[n] = '\0';
    path = parse_drop_uri(buf);
  }
  if (path) {
    free(g_win.pending_drop);
    g_win.pending_drop = path;
    win_push(20, 0, 0, 0);
  }
}

static void dnd_device_data_offer(void *data, struct wl_data_device *dd,
                                  struct wl_data_offer *offer) {
  (void)data;
  (void)dd;
  // A new offer arrives before any enter (drag) or selection (clipboard) event.  Keep its
  // pointer separately: selection offers are destroyed immediately in dnd_device_selection,
  // and leaving that freed proxy in dnd_offer would later send a stale wl_data_offer request
  // (e.g. destroy = opcode 2) on a recycled object id (crash / invalid method 2).
  if (g_win.pending_offer && g_win.pending_offer != offer)
    wl_data_offer_destroy(g_win.pending_offer);
  if (g_win.dnd_offer && g_win.dnd_offer != offer) {
    if (g_win.dnd_offer == g_win.pending_offer) g_win.pending_offer = NULL;
    wl_data_offer_destroy(g_win.dnd_offer);
    g_win.dnd_offer = NULL;
  }
  g_win.pending_offer = offer;
  g_win.dnd_has_uri = 0;
  g_win.dnd_has_plain = 0;
  if (offer) wl_data_offer_add_listener(offer, &dnd_offer_listener, NULL);
}

static void dnd_device_enter(void *data, struct wl_data_device *dd, uint32_t serial,
                             struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y,
                             struct wl_data_offer *offer) {
  (void)data;
  (void)dd;
  (void)surface;
  (void)x;
  (void)y;
  if (!offer) return;
  // This offer is the drag-and-drop offer; it is now owned by dnd_offer until drop or the
  // next data_offer replaces it.
  if (g_win.pending_offer == offer) g_win.pending_offer = NULL;
  if (g_win.dnd_offer && g_win.dnd_offer != offer) wl_data_offer_destroy(g_win.dnd_offer);
  g_win.dnd_offer = offer;
  const char *mime = g_win.dnd_has_uri ? "text/uri-list" : (g_win.dnd_has_plain ? "text/plain" : NULL);
  if (mime) wl_data_offer_accept(offer, serial, mime);
}

static void dnd_device_leave(void *data, struct wl_data_device *dd) {
  (void)data;
  (void)dd;
}

static void dnd_device_motion(void *data, struct wl_data_device *dd, uint32_t time, wl_fixed_t x,
                              wl_fixed_t y) {
  (void)data;
  (void)dd;
  (void)time;
  (void)x;
  (void)y;
}

static void dnd_device_drop(void *data, struct wl_data_device *dd) {
  (void)data;
  (void)dd;
  struct wl_data_offer *offer = g_win.dnd_offer;
  if (!offer) return;
  if (g_win.dnd_has_uri) {
    dnd_read_offer(offer, "text/uri-list", 1);
  } else if (g_win.dnd_has_plain) {
    dnd_read_offer(offer, "text/plain", 0);
  }
  if (g_win.data_device_manager_version >= 3) wl_data_offer_finish(offer);
  wl_data_offer_destroy(offer);
  g_win.dnd_offer = NULL;
  g_win.dnd_has_uri = 0;
  g_win.dnd_has_plain = 0;
}

static void dnd_device_selection(void *data, struct wl_data_device *dd,
                                 struct wl_data_offer *offer) {
  (void)data;
  (void)dd;
  // Clipboard selection offer: we do not read clipboard contents, so destroy it right away
  // and never leave it referenced by a member field.
  if (offer && g_win.pending_offer == offer) g_win.pending_offer = NULL;
  if (offer) wl_data_offer_destroy(offer);
}

static const struct wl_data_device_listener dnd_device_listener = {
    .data_offer = dnd_device_data_offer,
    .enter = dnd_device_enter,
    .leave = dnd_device_leave,
    .motion = dnd_device_motion,
    .drop = dnd_device_drop,
    .selection = dnd_device_selection,
};

// --- registry -------------------------------------------------------------------------

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version) {
  (void)data;
  if (strcmp(interface, wl_compositor_interface.name) == 0) {
    uint32_t v = version < 4 ? version : 4;
    g_win.compositor = wl_registry_bind(registry, name, &wl_compositor_interface, v);
  } else if (strcmp(interface, wl_shm_interface.name) == 0) {
    g_win.shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
    uint32_t v = version < 5 ? version : 5;
    g_win.wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, v);
    xdg_wm_base_add_listener(g_win.wm_base, &wm_listener, NULL);
  } else if (g_win.want_dmabuf && strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0) {
    uint32_t v = version < 3 ? version : 3;
    g_win.linux_dmabuf = wl_registry_bind(registry, name, &zwp_linux_dmabuf_v1_interface, v);
    zwp_linux_dmabuf_v1_add_listener(g_win.linux_dmabuf, &dmabuf_listener, NULL);
  } else if (strcmp(interface, wp_cursor_shape_manager_v1_interface.name) == 0) {
    g_win.cursor_shape_manager = wl_registry_bind(registry, name,
                                                   &wp_cursor_shape_manager_v1_interface, 1);
  } else if (strcmp(interface, wl_output_interface.name) == 0) {
    if (g_win.output_count < 8) {
      uint32_t v = version < 4 ? version : 4;
      struct wl_output *out = wl_registry_bind(registry, name, &wl_output_interface, v);
      g_win.outputs[g_win.output_count++] = out;
      wl_output_add_listener(out, &output_listener, NULL);
    }
  } else if (strcmp(interface, wl_seat_interface.name) == 0) {
    uint32_t v = version < 5 ? version : 5;
    g_win.seat = wl_registry_bind(registry, name, &wl_seat_interface, v);
    wl_seat_add_listener(g_win.seat, &seat_listener, NULL);
    dnd_setup_device();
  } else if (strcmp(interface, wl_data_device_manager_interface.name) == 0) {
    uint32_t v = version < 3 ? version : 3;
    g_win.data_device_manager_version = v;
    g_win.data_device_manager =
        wl_registry_bind(registry, name, &wl_data_device_manager_interface, v);
    dnd_setup_device();
  } else if (strcmp(interface, wp_presentation_interface.name) == 0) {
    g_win.presentation = wl_registry_bind(registry, name, &wp_presentation_interface, 1);
    wp_presentation_add_listener(g_win.presentation, &presentation_listener, NULL);
  }
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

// --- buffer pool ----------------------------------------------------------------------

static void buffer_destroy(BpBuffer *b) {
  if (b->buffer) wl_buffer_destroy(b->buffer);
  if (b->data) munmap(b->data, b->size);
  *b = (BpBuffer){0};
}

static bool buffer_alloc(int width, int height, BpBuffer *out) {
  if (width <= 0 || height <= 0) {
    bp_set_error("window has no size");
    return false;
  }
  int stride = width * 4;
  size_t size = (size_t)stride * (size_t)height;
  int fd = memfd_create("bloodplayer-shm", MFD_CLOEXEC);
  if (fd < 0) {
    bp_set_error("memfd_create failed: %s", strerror(errno));
    return false;
  }
  if (ftruncate(fd, (off_t)size) < 0) {
    bp_set_error("ftruncate failed: %s", strerror(errno));
    close(fd);
    return false;
  }
  void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    bp_set_error("mmap failed: %s", strerror(errno));
    close(fd);
    return false;
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(g_win.shm, fd, (int32_t)size);
  struct wl_buffer *buffer =
      wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  if (!buffer) {
    bp_set_error("wl_shm_pool_create_buffer failed");
    munmap(data, size);
    return false;
  }
  *out = (BpBuffer){.buffer = buffer,
                    .data = data,
                    .size = size,
                    .width = width,
                    .height = height,
                    .stride = stride,
                    .busy = false};
  wl_buffer_add_listener(buffer, &buffer_listener, out);
  return true;
}

// --- exported window API --------------------------------------------------------------

static uint64_t window_poll_impl(int64_t watch_fd, int64_t timeout_ms) {
  if (!g_win.connected) {
    if (watch_fd >= 0) {
      struct pollfd p = {.fd = (int)watch_fd, .events = POLLIN};
      int r = poll(&p, 1, timeout_ms < 0 ? -1 : (int)timeout_ms);
      return (r > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR))) ? 2 : 0;
    }
    if (timeout_ms > 0) {
      struct timespec ts = {.tv_sec = timeout_ms / 1000,
                            .tv_nsec = (timeout_ms % 1000) * 1000000};
      nanosleep(&ts, NULL);
    }
    return 0;
  }
  // Fullscreen auto-hide: once the controller times out, hide the pointer cursor too. The
  // next pointer motion makes ui_visible_now() true and restores it via pointer_update_cursor.
  if (g_win.fullscreen && g_win.pointer && g_win.pointer_inside && !g_win.cursor_hidden &&
      !ui_visible_now()) {
    pointer_update_cursor(g_win.pointer_serial);
  }
  struct wl_display *d = g_win.display;
  if (wl_display_dispatch_pending(d) < 0) {
    g_win.closed = true;
    g_win.connected = false;
    win_push(3, 0, 0, 0);
    return 0;
  }
  wl_display_flush(d);
  if (wl_display_prepare_read(d) != 0) {
    // Events arrived while flushing; dispatch them and report readiness.
    if (wl_display_dispatch_pending(d) < 0) {
      g_win.closed = true;
      g_win.connected = false;
      win_push(3, 0, 0, 0);
    }
    uint64_t bit = 1;
    if (watch_fd >= 0) {
      struct pollfd p = {.fd = (int)watch_fd, .events = POLLIN};
      if (poll(&p, 1, 0) > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR))) bit |= 2;
    }
    return bit;
  }
  struct pollfd pfds[2];
  int n = 1;
  pfds[0] = (struct pollfd){.fd = wl_display_get_fd(d), .events = POLLIN};
  if (watch_fd >= 0) {
    pfds[1] = (struct pollfd){.fd = (int)watch_fd, .events = POLLIN};
    n = 2;
  }
  int timeout = timeout_ms < 0 ? -1 : (int)timeout_ms;
  int r = poll(pfds, (nfds_t)n, timeout);
  uint64_t bits = 0;
  bool read_ok = false;
  if (r > 0 && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
    if (wl_display_read_events(d) == 0) {
      read_ok = true;
      bits |= 1;
    } else {
      wl_display_cancel_read(d);
      g_win.closed = true;
      g_win.connected = false;
      win_push(3, 0, 0, 0);
    }
  } else {
    wl_display_cancel_read(d);
  }
  if (r > 0 && n == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) bits |= 2;
  if (read_ok) {
    if (wl_display_dispatch_pending(d) < 0) {
      g_win.closed = true;
      g_win.connected = false;
      win_push(3, 0, 0, 0);
    }
  }
  return bits;
}

int bp_window_open(const char *title, int width, int height, int flags) {
  bp_clear_error();
  if (g_win.connected) {
    bp_set_error("window already open");
    return -1;
  }
  memset(&g_win, 0, sizeof(g_win));
  g_win.pres_clock_id = CLOCK_MONOTONIC;
  g_win.ui_speed_milli = 1000;
  g_win.ui_scale_milli = 700;
  g_win.ui_volume_milli = 1000;
  g_win.ui_hide_ms = 2500;
  g_win.ui_hide_ns = 2500000000ull;
  g_win.width = width > 0 ? width : 1280;
  g_win.height = height > 0 ? height : 720;
  g_win.want_dmabuf = (flags & 4) ? 1 : 0;
  if (title) snprintf(g_win.title, sizeof(g_win.title), "%s", title);
  g_win.display = wl_display_connect(NULL);
  if (!g_win.display) {
    bp_set_error("cannot connect to Wayland display (WAYLAND_DISPLAY=%s)",
                 getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "unset");
    return -1;
  }
  g_win.connected = true;
  g_win.registry = wl_display_get_registry(g_win.display);
  wl_registry_add_listener(g_win.registry, &registry_listener, NULL);
  if (wl_display_roundtrip(g_win.display) < 0) {
    bp_set_error("Wayland registry roundtrip failed");
    bp_window_close();
    return -1;
  }
  if ((flags & 2) || (flags & 4)) {
    // Second roundtrip collects wl_output modes and/or linux-dmabuf formats and modifiers.
    (void)wl_display_roundtrip(g_win.display);
  }
  if (flags & 2) {
    if (g_win.screen_w > 0 && g_win.screen_h > 0) {
      int sw = g_win.screen_w, sh = g_win.screen_h;
      if (g_win.width > sw || g_win.height > sh) {
        if ((int64_t)g_win.width * sh > (int64_t)g_win.height * sw) {
          int nh = (int)((int64_t)g_win.height * sw / g_win.width);
          g_win.width = sw;
          g_win.height = nh < 1 ? 1 : nh;
        } else {
          int nw = (int)((int64_t)g_win.width * sh / g_win.height);
          g_win.height = sh;
          g_win.width = nw < 1 ? 1 : nw;
        }
      }
    }
  }
  if (!g_win.compositor || !g_win.shm || !g_win.wm_base) {
    bp_set_error("Wayland compositor lacks required globals (compositor=%d shm=%d xdg_wm_base=%d)",
                 g_win.compositor != NULL, g_win.shm != NULL, g_win.wm_base != NULL);
    bp_window_close();
    return -1;
  }
  g_win.surface = wl_compositor_create_surface(g_win.compositor);
  g_win.xdg_surface = xdg_wm_base_get_xdg_surface(g_win.wm_base, g_win.surface);
  xdg_surface_add_listener(g_win.xdg_surface, &xdg_surface_listener, NULL);
  g_win.toplevel = xdg_surface_get_toplevel(g_win.xdg_surface);
  xdg_toplevel_add_listener(g_win.toplevel, &toplevel_listener, NULL);
  xdg_toplevel_set_title(g_win.toplevel, g_win.title);
  xdg_toplevel_set_app_id(g_win.toplevel, "bloodplayer");
  if (flags & 1) xdg_toplevel_set_fullscreen(g_win.toplevel, NULL);
  wl_surface_commit(g_win.surface);

  // Wait for the initial xdg_surface.configure before attaching a buffer.
  uint64_t deadline = bp_mono_ns() + 2000000000ull;
  while (!g_win.configured && !g_win.closed) {
    uint64_t now = bp_mono_ns();
    if (now >= deadline) {
      bp_set_error("timed out waiting for xdg_surface.configure");
      bp_window_close();
      return -1;
    }
    uint64_t ms = (deadline - now) / 1000000ull;
    if (ms > 50) ms = 50;
    window_poll_impl(-1, (int64_t)ms);
  }
  if (g_win.closed) {
    bp_set_error("window closed before it was configured");
    bp_window_close();
    return -1;
  }
  g_win.ui_layout = bp_ui_layout(g_win.width, g_win.height, 0, 1000);
  if (!g_win.cursor_shape_manager) (void)create_cursor_fallback();
  return 0;
}

void bp_window_close(void) {
  for (int i = 0; i < BP_MAX_BUFFERS; i++) buffer_destroy(&g_win.buffers[i]);
  for (int i = 0; i < 4; i++) {
    if (g_win.dslots[i].buffer) wl_buffer_destroy(g_win.dslots[i].buffer);
  }
  if (g_win.linux_dmabuf) zwp_linux_dmabuf_v1_destroy(g_win.linux_dmabuf);
  if (g_win.pending_offer) wl_data_offer_destroy(g_win.pending_offer);
  if (g_win.dnd_offer && g_win.dnd_offer != g_win.pending_offer)
    wl_data_offer_destroy(g_win.dnd_offer);
  if (g_win.data_device) wl_data_device_destroy(g_win.data_device);
  if (g_win.data_device_manager) wl_data_device_manager_destroy(g_win.data_device_manager);
  free(g_win.pending_drop);
  free(g_win.ui_overlay_buf);
  for (int i = 0; i < g_win.output_count; i++) {
    if (g_win.outputs[i]) wl_output_destroy(g_win.outputs[i]);
  }
  if (g_win.cursor_shape_device) wp_cursor_shape_device_v1_destroy(g_win.cursor_shape_device);
  if (g_win.pointer) wl_pointer_release(g_win.pointer);
  if (g_win.keyboard) wl_keyboard_release(g_win.keyboard);
  if (g_win.cursor_surface) wl_surface_destroy(g_win.cursor_surface);
  if (g_win.cursor_buffer) wl_buffer_destroy(g_win.cursor_buffer);
  if (g_win.cursor_data) munmap(g_win.cursor_data, g_win.cursor_size);
  if (g_win.cursor_shape_manager) wp_cursor_shape_manager_v1_destroy(g_win.cursor_shape_manager);
  if (g_win.seat) wl_seat_destroy(g_win.seat);
  if (g_win.toplevel) xdg_toplevel_destroy(g_win.toplevel);
  if (g_win.xdg_surface) xdg_surface_destroy(g_win.xdg_surface);
  if (g_win.surface) wl_surface_destroy(g_win.surface);
  if (g_win.wm_base) xdg_wm_base_destroy(g_win.wm_base);
  if (g_win.shm) wl_shm_destroy(g_win.shm);
  if (g_win.compositor) wl_compositor_destroy(g_win.compositor);
  if (g_win.presentation) wp_presentation_destroy(g_win.presentation);
  if (g_win.registry) wl_registry_destroy(g_win.registry);
  if (g_win.display) {
    wl_display_flush(g_win.display);
    wl_display_disconnect(g_win.display);
  }
  memset(&g_win, 0, sizeof(g_win));
  g_win.pres_clock_id = CLOCK_MONOTONIC;
}

int bp_window_width(void) { return g_win.width; }
int bp_window_height(void) { return g_win.height; }
int bp_window_ready(void) { return g_win.connected && g_win.configured ? 1 : 0; }

void bp_window_set_title(const char *title) {
  if (!title) return;
  snprintf(g_win.title, sizeof(g_win.title), "%s", title);
  if (g_win.toplevel) xdg_toplevel_set_title(g_win.toplevel, g_win.title);
}

void bp_window_set_fullscreen(int on) {
  if (!g_win.toplevel) return;
  if (on)
    xdg_toplevel_set_fullscreen(g_win.toplevel, NULL);
  else
    xdg_toplevel_unset_fullscreen(g_win.toplevel);
}

uint64_t bp_window_poll(int64_t watch_fd, int64_t timeout_ms) {
  return window_poll_impl(watch_fd, timeout_ms);
}

uint64_t bp_window_next_event(uint64_t *out) {
  if (g_win.ev_head == g_win.ev_tail) return 0;
  BpEvent e = g_win.events[g_win.ev_head];
  g_win.ev_head = (g_win.ev_head + 1) % BP_MAX_EVENTS;
  if (out) {
    out[0] = e.a;
    out[1] = e.b;
    out[2] = e.c;
  }
  return e.type;
}

static int buffers_allocated(void) {
  int n = 0;
  for (int i = 0; i < BP_MAX_BUFFERS; i++) n += g_win.buffers[i].buffer != NULL;
  return n;
}

int bp_window_acquire(BpWindowBuffer *out) {
  if (!g_win.connected || !g_win.surface) {
    bp_set_error("window is not open");
    return -1;
  }
  int want_w = g_win.width, want_h = g_win.height;
  if (want_w <= 0 || want_h <= 0) {
    bp_set_error("window has no size");
    return -1;
  }
  uint64_t deadline = bp_mono_ns() + 500000000ull;
  for (;;) {
    int empty = -1;
    int stale = -1;
    // Slots are never moved: wl_buffer release listeners point at stable slot storage.
    for (int i = 0; i < BP_MAX_BUFFERS; i++) {
      BpBuffer *b = &g_win.buffers[i];
      if (!b->buffer) {
        if (empty < 0) empty = i;
        continue;
      }
      if (b->busy) continue;
      if (b->width == want_w && b->height == want_h) {
        *out = (BpWindowBuffer){.index = i,
                                .width = b->width,
                                .height = b->height,
                                .stride = b->stride,
                                .data = b->data};
        return 0;
      }
      if (stale < 0) stale = i;
    }
    int slot = stale >= 0 ? stale : empty;
    if (slot >= 0) {
      if (g_win.buffers[slot].buffer) buffer_destroy(&g_win.buffers[slot]);
      if (!buffer_alloc(want_w, want_h, &g_win.buffers[slot])) return -1;
      BpBuffer *b = &g_win.buffers[slot];
      *out = (BpWindowBuffer){.index = slot,
                              .width = b->width,
                              .height = b->height,
                              .stride = b->stride,
                              .data = b->data};
      return 0;
    }
    // All buffers are in flight: pump the display until the compositor releases one.
    if (bp_mono_ns() >= deadline) {
      bp_set_error("timed out waiting for a free Wayland shm buffer");
      return -1;
    }
    window_poll_impl(-1, 8);
    if (!g_win.connected) {
      bp_set_error("Wayland connection closed");
      return -1;
    }
  }
}

void bp_window_commit(int buffer_index, uint64_t *commit_age_ns, int *reused) {
  BpBuffer *b = &g_win.buffers[buffer_index];
  wl_surface_attach(g_win.surface, b->buffer, 0, 0);
  wl_surface_damage(g_win.surface, 0, 0, b->width, b->height);
  if (g_win.presentation) {
    struct wp_presentation_feedback *fb = wp_presentation_feedback(g_win.presentation, g_win.surface);
    if (fb) wp_presentation_feedback_add_listener(fb, &feedback_listener, NULL);
  }
  wl_surface_commit(g_win.surface);
  wl_display_flush(g_win.display);
  b->busy = true;
  g_win.commits++;
  uint64_t age = bp_mono_ns() - bp_boot_ns();
  g_win.last_commit_age_ns = age;
  if (commit_age_ns) *commit_age_ns = age;
  if (reused) *reused = 1;
}

// Called by bp_present.c before drawing/committing so the controls reflect current state.
// ui words: [playing, pos_ns, duration_ns, speed_milli, ui_scale_milli, volume_milli,
//            auto_hide_ms, audio_on, config_saved]
void bp_window_set_ui(const uint64_t *ui, uint64_t ui_len) {
  g_win.ui_playing = (ui_len > 0 && ui && ui[0]) ? 1 : 0;
  g_win.ui_pos_ns = (ui_len > 1 && ui) ? ui[1] : 0;
  g_win.ui_duration_ns = (ui_len > 2 && ui) ? ui[2] : 0;
  g_win.ui_speed_milli = (ui_len > 3 && ui && ui[3]) ? ui[3] : 1000;
  if (ui_len > 4 && ui && ui[4]) g_win.ui_scale_milli = ui[4];
  if (ui_len > 5 && ui) g_win.ui_volume_milli = ui[5] > 2000 ? 2000 : ui[5];
  if (ui_len > 6 && ui && ui[6]) g_win.ui_hide_ms = ui[6];
  if (ui_len > 7 && ui) g_win.ui_audio_on = ui[7] ? 1 : 0;
  if (ui_len > 8 && ui) g_win.ui_saved = ui[8] ? 1 : 0;
  if (ui_len > 9 && ui) g_win.ui_muted = ui[9] ? 1 : 0;
  if (ui_len > 10 && ui) g_win.ui_live = ui[10] ? 1 : 0;
  if (ui_len > 11 && ui) g_win.ui_audio_only = ui[11] ? 1 : 0;
  if (ui_len > 12 && ui) g_win.ui_scaler = ui[12] ? 1 : 0;
  if (ui_len > 13 && ui) g_win.ui_zoom = ui[13];
  if (ui_len > 14 && ui) g_win.ui_sub_scale_pct = ui[14] ? ui[14] : 100;
  if (ui_len > 15 && ui) g_win.ui_sub_pos_pct = ui[15];
  if (ui_len > 16 && ui) g_win.ui_audio_lang = ui[16];
  if (ui_len > 17 && ui) g_win.ui_sub_lang = ui[17];
  if (g_win.ui_scale_milli == 0) g_win.ui_scale_milli = 700;
  if (g_win.ui_hide_ms == 0) g_win.ui_hide_ms = 2500;
  g_win.ui_hide_ns = g_win.ui_hide_ms * 1000000ull;
  bp_ui_set_scale((double)g_win.ui_scale_milli / 1000.0);
  ui_refresh_layout();
  if (g_win.pointer_inside && !g_win.dragging && !g_win.vol_dragging) pointer_update_hover();
}

static BpUiSettingsView window_settings_view(void) {
  BpUiSettingsView sv;
  memset(&sv, 0, sizeof(sv));
  sv.open = g_win.settings_open;
  sv.hover_action = g_win.settings_hover;
  sv.ui_scale_pct = (int)((g_win.ui_scale_milli + 5) / 10);
  sv.volume_pct = (int)((g_win.ui_volume_milli + 5) / 10);
  sv.auto_hide_ms = (int)g_win.ui_hide_ms;
  sv.saved = g_win.ui_saved ? 1 : 0;
  sv.muted = g_win.ui_muted ? 1 : 0;
  sv.volume_open = g_win.vol_open ? 1 : 0;
  sv.live = (g_win.ui_live || g_win.ui_audio_only) ? 1 : 0;
  sv.scaler = (int)g_win.ui_scaler;
  sv.zoom = (int)g_win.ui_zoom;
  sv.sub_scale_pct = g_win.ui_sub_scale_pct ? (int)g_win.ui_sub_scale_pct : 100;
  sv.sub_pos = (int)g_win.ui_sub_pos_pct;
  sv.audio_lang = (unsigned)g_win.ui_audio_lang;
  sv.sub_lang = (unsigned)g_win.ui_sub_lang;
  return sv;
}

void bp_window_draw_ui(uint8_t *buf, int stride, int width, int height) {
  if (!buf || (g_win.ui_duration_ns == 0 && !g_win.ui_live && !g_win.ui_audio_only)) return;
  if (!ui_visible_now()) return;
  if (g_win.ui_layout.width != width || g_win.ui_layout.height != height) ui_refresh_layout();
  BpUiSettingsView sv = window_settings_view();
  bp_ui_set_context(g_win.ctx_open, g_win.ctx_x, g_win.ctx_y, g_win.ctx_hover);
  bp_ui_draw(buf, stride, &g_win.ui_layout, g_win.ui_pos_ns, g_win.ui_duration_ns,
             (uint32_t)g_win.ui_speed_milli, (int)g_win.ui_playing, g_win.hover_control,
             g_win.dragging, g_win.drag_frac, g_win.menu_open, g_win.menu_hover, &sv);
}

#ifdef BLOODPLAYER_UI_SELF_TEST
int main(void) { return 0; }
#endif

int bp_window_dmabuf_supported(uint32_t format, uint64_t modifier) {
  if (!g_win.linux_dmabuf) return 0;
  for (int i = 0; i < g_win.dm_count; i++) {
    if (g_win.dm_fmt[i] == format && g_win.dm_mod[i] == modifier) return 1;
  }
  return 0;
}

int bp_window_dmabuf_slot_free(int slot) {
  if (slot < 0 || slot >= 4) return 0;
  return g_win.dslots[slot].busy ? 0 : 1;
}

void bp_window_dmabuf_reset(int slot) {
  if (slot < 0 || slot >= 4) return;
  if (g_win.dslots[slot].busy) return;
  if (g_win.dslots[slot].buffer) wl_buffer_destroy(g_win.dslots[slot].buffer);
  memset(&g_win.dslots[slot], 0, sizeof(g_win.dslots[slot]));
}

int bp_window_commit_dmabuf(int slot, int fd, uint32_t offset, uint32_t stride, int width,
                            int height, uint32_t format, uint64_t modifier,
                            uint64_t *commit_age) {
  if (!g_win.connected || !g_win.surface || !g_win.linux_dmabuf) {
    bp_set_error("dmabuf presentation is not available on this compositor");
    return -1;
  }
  if (slot < 0 || slot >= 4) {
    bp_set_error("invalid dmabuf slot");
    return -1;
  }
  if (g_win.dslots[slot].busy) {
    bp_set_error("dmabuf slot still in flight");
    return -1;
  }
  if (g_win.dslots[slot].buffer &&
      (g_win.dslots[slot].width != width || g_win.dslots[slot].height != height ||
       g_win.dslots[slot].format != format || g_win.dslots[slot].stride != stride ||
       g_win.dslots[slot].offset != offset || g_win.dslots[slot].modifier != modifier)) {
    wl_buffer_destroy(g_win.dslots[slot].buffer);
    g_win.dslots[slot].buffer = NULL;
  }
  if (!g_win.dslots[slot].buffer) {
    struct zwp_linux_buffer_params_v1 *params =
        zwp_linux_dmabuf_v1_create_params(g_win.linux_dmabuf);
    zwp_linux_buffer_params_v1_add(params, fd, 0, offset, stride, (uint32_t)(modifier >> 32),
                                   (uint32_t)(modifier & 0xffffffffu));
    struct wl_buffer *buffer =
        zwp_linux_buffer_params_v1_create_immed(params, width, height, format, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    if (!buffer) {
      bp_set_error("failed to create dmabuf wl_buffer");
      return -1;
    }
    g_win.dslots[slot].buffer = buffer;
    g_win.dslots[slot].width = width;
    g_win.dslots[slot].height = height;
    g_win.dslots[slot].format = format;
    g_win.dslots[slot].stride = stride;
    g_win.dslots[slot].offset = offset;
    g_win.dslots[slot].modifier = modifier;
    wl_buffer_add_listener(buffer, &dmabuf_buffer_listener, &g_win.dslots[slot].busy);
  }
  wl_surface_attach(g_win.surface, g_win.dslots[slot].buffer, 0, 0);
  wl_surface_damage(g_win.surface, 0, 0, width, height);
  if (g_win.presentation) {
    struct wp_presentation_feedback *fb =
        wp_presentation_feedback(g_win.presentation, g_win.surface);
    if (fb) wp_presentation_feedback_add_listener(fb, &feedback_listener, NULL);
  }
  wl_surface_commit(g_win.surface);
  wl_display_flush(g_win.display);
  g_win.dslots[slot].busy = 1;
  g_win.commits++;
  uint64_t age = bp_mono_ns() - bp_boot_ns();
  g_win.last_commit_age_ns = age;
  if (commit_age) *commit_age = age;
  return 0;
}

int bp_window_ui_overlay(uint8_t **pixels, int *width, int *height, int *stride) {
  if ((g_win.ui_duration_ns == 0 && !g_win.ui_live && !g_win.ui_audio_only) || !ui_visible_now())
    return 0;
  int w = g_win.width, h = g_win.height;
  if (w <= 0 || h <= 0) return 0;
  if (g_win.ui_layout.width != w || g_win.ui_layout.height != h) ui_refresh_layout();
  // The context menu makes the overlay full-window; publish that UI state BEFORE asking for
  // the overlay height so the buffer is allocated and drawn with the same top/size.
  bp_ui_set_context(g_win.ctx_open, g_win.ctx_x, g_win.ctx_y, g_win.ctx_hover);
  int oh = bp_ui_overlay_height(w, h, g_win.menu_open, g_win.settings_open, g_win.vol_open);
  if (oh <= 0) return 0;
  size_t need = (size_t)w * (size_t)oh * 4u;
  if (need > g_win.ui_overlay_cap) {
    uint8_t *nb = realloc(g_win.ui_overlay_buf, need);
    if (!nb) return 0;
    g_win.ui_overlay_buf = nb;
    g_win.ui_overlay_cap = need;
  }
  int st = w * 4;
  BpUiSettingsView sv = window_settings_view();
  bp_ui_draw_overlay(g_win.ui_overlay_buf, st, w, h, g_win.ui_pos_ns, g_win.ui_duration_ns,
                     (uint32_t)g_win.ui_speed_milli, (int)g_win.ui_playing, g_win.hover_control,
                     g_win.dragging, g_win.drag_frac, g_win.menu_open, g_win.menu_hover, &sv);
  if (pixels) *pixels = g_win.ui_overlay_buf;
  if (width) *width = w;
  if (height) *height = oh;
  if (stride) *stride = st;
  return 1;
}

// --- exported FFI ---------------------------------------------------------------------

BP_EXPORT uint64_t bloodplayer_window_open(const uint8_t *title, uint64_t title_len,
                                           uint64_t width, uint64_t height, uint64_t flags) {
  char *t = NULL;
  if (title && title_len > 0) {
    t = bp_strdup_slice(title, title_len, "title");
    if (!t) return 1;
  }
  int r = bp_window_open(t ? t : "bloodplayer", (int)width, (int)height, (int)(flags & 7));
  free(t);
  return r == 0 ? 0 : 1;
}

BP_EXPORT uint64_t bloodplayer_ui_set_scale(uint64_t scale_milli) {
  bp_ui_set_scale((double)scale_milli / 1000.0);
  return 0;
}

BP_EXPORT uint64_t bloodplayer_ui_animating(void) {
  // Only animate while the controls (and therefore the play-button fluid) are on screen.
  if (!g_win.connected || !ui_visible_now()) return 0;
  return bp_ui_fluid_animating() ? 1 : 0;
}

// Open/close/toggle the settings panel (want: 1 open, 0 close, -1 toggle). Returns the new
// open state. Used by the control protocol (`ctl settings open|close|toggle`).
BP_EXPORT uint64_t bloodplayer_window_settings(int64_t want) {
  bp_clear_error();
  if (!g_win.connected) {
    bp_set_error("window is not open");
    return 0;
  }
  if (want < 0) g_win.settings_open = !g_win.settings_open;
  else g_win.settings_open = want != 0;
  if (g_win.settings_open) {
    g_win.menu_open = 0;
    g_win.menu_hover = -1;
  }
  g_win.settings_hover = 0;
  if (g_win.pointer_inside) (void)pointer_update_hover();
  win_push(12, 0, 0, 0);
  return g_win.settings_open ? 1 : 0;
}

BP_EXPORT uint64_t bloodplayer_window_set_subtitle(const uint8_t *text, uint64_t len) {
  if (!text || len == 0) {
    bp_ui_set_subtitle("");
    return 0;
  }
  // Cap at the UI subtitle buffer; NUL-terminate a temporary copy.
  char *s = malloc((size_t)len + 1);
  if (!s) return 1;
  memcpy(s, text, (size_t)len);
  s[len] = '\0';
  bp_ui_set_subtitle(s);
  free(s);
  return 0;
}

BP_EXPORT uint64_t bloodplayer_window_context(int64_t x, int64_t y) {
  if (!g_win.connected) return 0;
  if (x < 0 || y < 0) {
    g_win.ctx_open = 0;
    g_win.ctx_hover = -1;
  } else {
    g_win.settings_open = 0;
    g_win.settings_hover = 0;
    g_win.menu_open = 0;
    g_win.menu_hover = -1;
    g_win.ctx_open = 1;
    g_win.ctx_x = (double)x;
    g_win.ctx_y = (double)y;
    g_win.ctx_hover = -1;
  }
  if (g_win.pointer_inside) (void)pointer_update_hover();
  win_push(12, 0, 0, 0);
  return g_win.ctx_open ? 1 : 0;
}

BP_EXPORT uint64_t bloodplayer_window_set_subtitle_style(uint64_t scale_pct, uint64_t pos_pct) {
  bp_ui_set_subtitle_style((int)(scale_pct > 10000 ? 10000 : scale_pct),
                           (int)(pos_pct > 1000 ? 1000 : pos_pct));
  return 0;
}

BP_EXPORT uint64_t bloodplayer_window_take_drop(uint8_t *out, uint64_t cap) {
  if (!g_win.pending_drop) return 0;
  size_t len = strlen(g_win.pending_drop);
  if (out && cap) {
    size_t n = len > cap ? (size_t)cap : len;
    memcpy(out, g_win.pending_drop, n);
    len = n;
  } else {
    len = 0;
  }
  free(g_win.pending_drop);
  g_win.pending_drop = NULL;
  return (uint64_t)len;
}

BP_EXPORT uint64_t bloodplayer_window_close(void) {
  bp_window_close();
  return 0;
}

BP_EXPORT uint64_t bloodplayer_window_size(uint64_t *out) {
  out[0] = (uint64_t)bp_window_width();
  out[1] = (uint64_t)bp_window_height();
  return 0;
}

BP_EXPORT uint64_t bloodplayer_window_set_title(const uint8_t *title, uint64_t len) {
  char *t = bp_strdup_slice(title, len, "title");
  if (!t) return 1;
  bp_window_set_title(t);
  free(t);
  return 0;
}

BP_EXPORT uint64_t bloodplayer_window_set_fullscreen(uint64_t on) {
  bp_window_set_fullscreen(on != 0);
  return 0;
}

BP_EXPORT uint64_t bloodplayer_window_resize(uint64_t width, uint64_t height) {
  if (!g_win.connected) {
    bp_set_error("window is not open");
    return 1;
  }
  if (width == 0 || height == 0 || width > 16384 || height > 16384) {
    bp_set_error("invalid window size %llux%llu", (unsigned long long)width,
                 (unsigned long long)height);
    return 1;
  }
  g_win.width = (int)width;
  g_win.height = (int)height;
  return 0;
}

BP_EXPORT uint64_t bloodplayer_window_poll(int64_t watch_fd, int64_t timeout_ms) {
  return bp_window_poll(watch_fd, timeout_ms);
}

BP_EXPORT uint64_t bloodplayer_window_event(uint64_t *out) { return bp_window_next_event(out); }

BP_EXPORT uint64_t bloodplayer_window_info(uint64_t *out) {
  out[0] = (uint64_t)g_win.width;
  out[1] = (uint64_t)g_win.height;
  out[2] = g_win.presented_count;
  out[3] = g_win.last_presented_age_ns;
  out[4] = g_win.last_commit_age_ns;
  out[5] = (uint64_t)buffers_allocated();
  out[6] = g_win.configured ? 1 : 0;
  out[7] = g_win.commits;
  return 0;
}
