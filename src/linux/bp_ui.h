// Software-rendered playback controls in the blood-lang.org ink style: Anton display
// glyphs, blood-drop play button, rough ink-stamp timeline/speed/settings controls, a
// pop-up speed list and an in-window settings panel.
#ifndef BP_UI_H
#define BP_UI_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
  int width, height;
  // Visual unit: ui_scale * clamp(height / 360, 1, 3). ui_scale defaults to 0.7 (70% of
  // the original size) and is configurable/scaled live on the settings page (0.5..1.5).
  double unit;
  int scale;   // ink rough-edge / stroke pixel scale: max(1, lround(unit))
  int glyph_h; // Anton display glyph cell height in px (10 * unit)
  int bar_y, bar_h;
  int cy;
  int btn_cx, btn_cy, btn_r; // blood-drop play/pause button (circle centre + radius)
  int btn_x, btn_y, btn_size;
  int cur_x, cur_y, cur_w;
  int dur_x, dur_y, dur_w;
  int speed_x, speed_y, speed_w, speed_h;
  int settings_x, settings_y, settings_w, settings_h; // settings ink-stamp button
  int mute_x, mute_y, mute_w, mute_h;                 // mute ink-stamp button (speaker)
  int vol_x, vol_y, vol_w, vol_h;                     // vertical volume flyout above the mute stamp
  int track_x, track_y, track_w, track_h;
  int handle_r;
  int gap;
  int text_h;
} BpUiLayout;

typedef struct {
  int x, y, w, h;
  int item_h, pad, count;
} BpUiMenu;

typedef struct {
  int x, y, w, h;
  int item_h, pad, count;
} BpUiContext;

enum {
  BP_UI_CTX_PLAY = 0,
  BP_UI_CTX_MUTE = 1,
  BP_UI_CTX_NEXT = 2,
  BP_UI_CTX_AUDIO_TRACK = 3,
  BP_UI_CTX_SUBTITLES = 4,
  BP_UI_CTX_FULLSCREEN = 5,
  BP_UI_CTX_SETTINGS = 6,
  BP_UI_CTX_COUNT = 7,
};

typedef struct {
  int x, y, w, h;
  int pad;
  int header_y, header_h;
  int row_y[9];
  int row_h;
  int btn_size, btn_gap;
  int minus_x; // left edge of the '-' button; '+' is minus_x + btn_size + btn_gap
  int footer_y, footer_h;
  int close_x, close_y, close_w, close_h;
} BpUiSettingsPanel;

// Values shown by the settings panel (owned by the session and passed through present/ui).
typedef struct {
  int open;
  int hover_action; // BP_UI_SETTINGS_HIT_* under the pointer (0 when none)
  int ui_scale_pct; // 50..150
  int volume_pct;   // 0..100
  int auto_hide_ms; // 500..10000
  int saved;        // config saved at least once this session
  int muted;        // 0/1 mute state shown by the main-bar speaker/volume controls
  int volume_open;  // 1 while the volume slider is revealed (hovering the speaker / dragging)
  int live;         // 1 for live/audio-only: controls stay available without a duration
  int scaler;       // 0 bilinear, 1 cubic
  int zoom;         // 0 fit, 1 actual, 2 fill
  int sub_scale_pct; // 50..250
  int sub_pos;      // 0..100
  unsigned audio_lang, sub_lang; // packed 3-letter code or AUTO/OFF/ANY specials
} BpUiSettingsView;

enum {
  BP_UI_HIT_NONE = 0,
  BP_UI_HIT_PLAY = 1,
  BP_UI_HIT_TIMELINE = 2,
  BP_UI_HIT_SPEED = 3,
  BP_UI_HIT_VIDEO = 4,
  BP_UI_HIT_SPEED_ITEM = 5,
  BP_UI_HIT_SETTINGS = 6,
  BP_UI_HIT_MUTE = 7,
  BP_UI_HIT_VOLUME = 8,
};

#define BP_UI_SETTINGS_ROWS 9
enum {
  BP_UI_SETTINGS_HIT_NONE = 0,
  BP_UI_SETTINGS_HIT_PANEL = 1, // inside the panel but not on a control (click swallowed)
  BP_UI_SETTINGS_HIT_UI_MINUS = 2,
  BP_UI_SETTINGS_HIT_UI_PLUS = 3,
  BP_UI_SETTINGS_HIT_VOL_MINUS = 4,
  BP_UI_SETTINGS_HIT_VOL_PLUS = 5,
  BP_UI_SETTINGS_HIT_HIDE_MINUS = 6,
  BP_UI_SETTINGS_HIT_HIDE_PLUS = 7,
  BP_UI_SETTINGS_HIT_SCALER_MINUS = 8,
  BP_UI_SETTINGS_HIT_SCALER_PLUS = 9,
  BP_UI_SETTINGS_HIT_ZOOM_MINUS = 10,
  BP_UI_SETTINGS_HIT_ZOOM_PLUS = 11,
  BP_UI_SETTINGS_HIT_SUB_SIZE_MINUS = 12,
  BP_UI_SETTINGS_HIT_SUB_SIZE_PLUS = 13,
  BP_UI_SETTINGS_HIT_SUB_POS_MINUS = 14,
  BP_UI_SETTINGS_HIT_SUB_POS_PLUS = 15,
  BP_UI_SETTINGS_HIT_AUDIO_LANG_MINUS = 16,
  BP_UI_SETTINGS_HIT_AUDIO_LANG_PLUS = 17,
  BP_UI_SETTINGS_HIT_SUB_LANG_MINUS = 18,
  BP_UI_SETTINGS_HIT_SUB_LANG_PLUS = 19,
  BP_UI_SETTINGS_HIT_CLOSE = 20,
};

// Speed list shown by the speed selector (milli-multiplier), top to bottom.
static const uint32_t BP_UI_SPEEDS[] = {250, 500, 750, 1000, 1500, 2000, 4000};
static const int BP_UI_SPEED_COUNT = 7;

// UI size factor (0.5..1.5, default 0.7 = 70% of the original controls).
void bp_ui_set_scale(double scale);
double bp_ui_scale(void);

BpUiLayout bp_ui_layout(int width, int height, uint64_t duration_ns, uint32_t speed_milli);
BpUiMenu bp_ui_menu(const BpUiLayout *L);
// Compact right-click context menu anchored at pointer (px,py), clamped to the window.
BpUiContext bp_ui_context(const BpUiLayout *L, double px, double py);
int bp_ui_context_item_at(const BpUiContext *C, double x, double y);
// Host-side overlay state for the context menu and subtitles (per-present globals).
void bp_ui_set_context(int open, double px, double py, int hover);
void bp_ui_set_subtitle(const char *text);
int bp_ui_subtitle_active(void);
// Bitmap subtitle layer (styled ASS via libass or PGS/DVB bitmap cues), straight RGBA; pass
// NULL / 0x0 to clear. When set it is drawn instead of the plain Anton text plate.
void bp_ui_set_subtitle_bitmap(const uint8_t *rgba, int w, int h);
int bp_ui_subtitle_bitmap_active(void);
// Subtitle size (50..250 percent) and vertical raise (0 = just above controls, 100 = high).
void bp_ui_set_subtitle_style(int scale_pct, int pos_pct);
BpUiSettingsPanel bp_ui_settings(const BpUiLayout *L);
// Index into BP_UI_SPEEDS under (x,y), or -1 when the point is outside the pop-up list.
int bp_ui_menu_item_at(const BpUiLayout *L, double x, double y);
// BP_UI_SETTINGS_HIT_* action under (x,y) when the settings panel is open.
int bp_ui_settings_hit(const BpUiLayout *L, double x, double y);
// Volume fraction (0 bottom .. 1 top) for a y coordinate inside the vertical volume flyout.
double bp_ui_volume_fraction(const BpUiLayout *L, double x, double y);
// Padded hover zone around the volume flyout + mute stamp: once open, the flyout stays visible
// until the pointer moves outside this margin (so it doesn't vanish at the exact edge).
int bp_ui_volume_hover_zone(const BpUiLayout *L, double x, double y);
// Returns a BP_UI_HIT_* value; for the timeline, writes the 0..1 position into *fraction.
int bp_ui_hit(const BpUiLayout *L, double x, double y, double *fraction);
void bp_ui_draw(uint8_t *buf, int stride, const BpUiLayout *L, uint64_t pos_ns,
                uint64_t duration_ns, uint32_t speed_milli, int playing, int hover,
                int dragging, double drag_frac, int menu_open, int hover_item,
                const BpUiSettingsView *settings);
// Draw only the bottom controls (+ pop-up speed list / settings panel / vertical volume
// flyout) as a premultiplied RGBA overlay for GPU compositing. `rgba` must hold
// width * bp_ui_overlay_height(width, height, menu_open, settings_open, volume_open) * 4 bytes
// and is zeroed.
int bp_ui_overlay_height(int width, int height, int menu_open, int settings_open,
                         int volume_open);
void bp_ui_draw_overlay(uint8_t *rgba, int stride, int width, int height, uint64_t pos_ns,
                        uint64_t duration_ns, uint32_t speed_milli, int playing, int hover,
                        int dragging, double drag_frac, int menu_open, int hover_item,
                        const BpUiSettingsView *settings);
uint32_t bp_ui_next_speed(uint32_t speed_milli);
void bp_ui_speed_label(uint32_t speed_milli, char *out, size_t cap);

// Blood-fluid play button simulation (metaball liquid drop around the play button).
// Pointer coordinates are offsets from the button centre in button radii.
void bp_ui_play_press(double dx_r, double dy_r);
void bp_ui_play_move(double dx_r, double dy_r);
void bp_ui_play_release(void);
// Advance the simulation by dt seconds (drawing also advances it by wall time).
void bp_ui_fluid_step(double dt);
void bp_ui_fluid_reset(void);
// 1 while the fluid needs animation frames (hover/heat, pulling, splash droplets or settling).
int bp_ui_fluid_animating(void);

#endif
