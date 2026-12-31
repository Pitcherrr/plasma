// Blood-themed playback controls in the site's ink idiom: real Anton display glyphs
// (pre-rasterized alpha masks, see bp_ui_glyphs.h), blood-drop buttons, rough ink-stamp
// timeline/speed/settings controls, a pop-up speed list and an in-window settings panel.
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "bp_ui.h"

#include "bp_ui_glyphs.h"

#include <ctype.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// blood-lang.org palette: near-black ink, warm paper, blood red.
#define BP_INK_R 10
#define BP_INK_G 10
#define BP_INK_B 12
#define BP_PAPER_R 244
#define BP_PAPER_G 241
#define BP_PAPER_B 234
#define BP_BLOOD_R 220
#define BP_BLOOD_G 31
#define BP_BLOOD_B 58
#define BP_BLOOD_HOT_R 242
#define BP_BLOOD_HOT_G 54
#define BP_BLOOD_HOT_B 82

// Default controls are 70% of the original UI size. The factor is configurable at runtime
// (settings page / config file, 0.5..1.5); clamp(height/360, 1, 3) remains the base bucket.
#define BP_UI_SIZE_SCALE 0.7
#define BP_UI_SCALE_MIN 0.5
#define BP_UI_SCALE_MAX 1.5

static int g_premult = 0;
static double g_ui_scale = BP_UI_SIZE_SCALE;
static int g_ctx_open = 0, g_ctx_hover = -1;
static double g_ctx_px = 0.0, g_ctx_py = 0.0;
static char g_subtitle[2048] = {0};
static uint8_t *g_sub_bmp = NULL;
static int g_sub_bmp_w = 0, g_sub_bmp_h = 0;
static size_t g_sub_bmp_cap = 0;
static int upx(double u, double v);
static double g_sub_scale = 1.0;
static double g_sub_pos = 0.0;

void bp_ui_set_context(int open, double px, double py, int hover) {
  g_ctx_open = open ? 1 : 0;
  g_ctx_px = px;
  g_ctx_py = py;
  g_ctx_hover = hover;
}

void bp_ui_set_subtitle(const char *text) {
  if (!text) {
    g_subtitle[0] = '\0';
    return;
  }
  snprintf(g_subtitle, sizeof(g_subtitle), "%s", text);
}

int bp_ui_subtitle_active(void) { return g_subtitle[0] != '\0' || (g_sub_bmp != NULL && g_sub_bmp_w > 0 && g_sub_bmp_h > 0); }

void bp_ui_set_subtitle_bitmap(const uint8_t *rgba, int w, int h) {
  if (!rgba || w <= 0 || h <= 0) {
    g_sub_bmp_w = 0;
    g_sub_bmp_h = 0;
    return;
  }
  size_t need = (size_t)w * (size_t)h * 4u;
  if (need > g_sub_bmp_cap) {
    uint8_t *nb = realloc(g_sub_bmp, need);
    if (!nb) {
      g_sub_bmp_w = 0;
      g_sub_bmp_h = 0;
      return;
    }
    g_sub_bmp = nb;
    g_sub_bmp_cap = need;
  }
  memcpy(g_sub_bmp, rgba, need);
  g_sub_bmp_w = w;
  g_sub_bmp_h = h;
}

int bp_ui_subtitle_bitmap_active(void) { return g_sub_bmp != NULL && g_sub_bmp_w > 0 && g_sub_bmp_h > 0; }

void bp_ui_set_subtitle_style(int scale_pct, int pos_pct) {
  double sc = (double)scale_pct / 100.0;
  if (!(sc >= 0.5)) sc = 0.5;
  if (sc > 2.5) sc = 2.5;
  double pos = (double)pos_pct;
  if (!(pos >= 0.0)) pos = 0.0;
  if (pos > 100.0) pos = 100.0;
  g_sub_scale = sc;
  g_sub_pos = pos;
}

static int subtitle_bottom_y(const BpUiLayout *L) {
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  int base = L->bar_y - upx(u, 12);
  int limit = L->bar_y > upx(u, 20) ? L->bar_y - upx(u, 20) : 0;
  int shift = (int)lround((g_sub_pos / 100.0) * (double)limit * 0.75);
  int y = base - shift;
  if (y < upx(u, 8)) y = upx(u, 8);
  return y;
}
void bp_ui_set_scale(double scale) {
  if (!(scale >= BP_UI_SCALE_MIN)) scale = BP_UI_SCALE_MIN; // also catches NaN
  if (scale > BP_UI_SCALE_MAX) scale = BP_UI_SCALE_MAX;
  g_ui_scale = scale;
}

double bp_ui_scale(void) { return g_ui_scale; }

// --- Anton glyphs ---------------------------------------------------------------------

static const BpUiGlyphMask *glyph_for(char c) {
  for (size_t i = 0; i < sizeof(BP_UI_GLYPHS) / sizeof(BP_UI_GLYPHS[0]); i++) {
    if (BP_UI_GLYPHS[i].ch == c) return &BP_UI_GLYPHS[i];
  }
  return NULL;
}

static double glyph_advance_units(char c) {
  const BpUiGlyphMask *g = glyph_for(c);
  return g ? (double)g->advance_units : 0.0;
}

static double text_width_px(const char *s, int glyph_h) {
  double w = 0.0;
  for (const char *c = s; *c; c++)
    w += glyph_advance_units(*c) * (double)glyph_h / BP_UI_GLYPH_SPAN_UNITS;
  return w;
}

static int text_width(const char *s, const BpUiLayout *L) {
  if (!s || !*s || L->glyph_h <= 0) return 0;
  return (int)ceil(text_width_px(s, L->glyph_h) - 1e-9);
}

static void format_time(char *out, size_t cap, uint64_t ns) {
  uint64_t total = ns / 1000000000ull;
  uint64_t h = total / 3600, m = (total % 3600) / 60, s = total % 60;
  if (h > 0)
    snprintf(out, cap, "%llu:%02llu:%02llu", (unsigned long long)h, (unsigned long long)m,
             (unsigned long long)s);
  else
    snprintf(out, cap, "%llu:%02llu", (unsigned long long)m, (unsigned long long)s);
}

static void format_hide_value(uint64_t ms, char *out, size_t cap) {
  uint64_t tenths = (ms + 50) / 100;
  if (tenths == 0) tenths = 1;
  snprintf(out, cap, "%llu.%lluS", (unsigned long long)(tenths / 10),
           (unsigned long long)(tenths % 10));
}

static const char *zoom_label(int z) {
  if (z == 1) return "ACTUAL";
  if (z == 2) return "FILL";
  return "FIT";
}

static void format_lang_value(unsigned code, char *out, size_t cap) {
  if (code == 0) {
    snprintf(out, cap, "AUTO");
  } else if (code == 1) {
    snprintf(out, cap, "OFF");
  } else if (code == 2) {
    snprintf(out, cap, "ANY");
  } else {
    unsigned a = (code >> 16) & 255u, b = (code >> 8) & 255u, c = code & 255u;
    if (a >= 'a' && a <= 'z') a -= 32;
    if (b >= 'a' && b <= 'z') b -= 32;
    if (c >= 'a' && c <= 'z') c -= 32;
    if (a < 'A' || a > 'Z' || b < 'A' || b > 'Z' || c < 'A' || c > 'Z') {
      snprintf(out, cap, "ANY");
    } else {
      snprintf(out, cap, "%c%c%c", (char)a, (char)b, (char)c);
    }
  }
}

void bp_ui_speed_label(uint32_t speed_milli, char *out, size_t cap) {
  uint32_t whole = speed_milli / 1000, frac = speed_milli % 1000;
  if (frac == 0) {
    snprintf(out, cap, "%ux", whole);
    return;
  }
  char f[4];
  snprintf(f, sizeof(f), "%03u", frac);
  int len = 3;
  while (len > 1 && f[len - 1] == '0') len--;
  f[len] = '\0';
  snprintf(out, cap, "%u.%sx", whole, f);
}

uint32_t bp_ui_next_speed(uint32_t speed_milli) {
  for (int i = 0; i < BP_UI_SPEED_COUNT; i++) {
    if (BP_UI_SPEEDS[i] == speed_milli) return BP_UI_SPEEDS[(i + 1) % BP_UI_SPEED_COUNT];
  }
  for (int i = 0; i < BP_UI_SPEED_COUNT; i++) {
    if (BP_UI_SPEEDS[i] > speed_milli) return BP_UI_SPEEDS[i];
  }
  return BP_UI_SPEEDS[0];
}

// --- layout ---------------------------------------------------------------------------

static int upx(double u, double v) {
  int r = (int)lround(u * v);
  return r < 1 ? 1 : r;
}

static int menu_pad_x(const BpUiLayout *L) { return upx(L->unit, 8); }
static int menu_bullet(const BpUiLayout *L) { return upx(L->unit, 6); }
static int menu_gap(const BpUiLayout *L) { return upx(L->unit, 4); }
static int speed_pad(const BpUiLayout *L) { return upx(L->unit, 7); }

BpUiLayout bp_ui_layout(int width, int height, uint64_t duration_ns, uint32_t speed_milli) {
  BpUiLayout L;
  memset(&L, 0, sizeof(L));
  L.width = width;
  L.height = height;
  if (width <= 0 || height <= 0) return L;
  int base = height / 360;
  if (base < 1) base = 1;
  if (base > 3) base = 3;
  double u = (double)base * g_ui_scale;
  L.unit = u;
  int ink = (int)lround(u);
  if (ink < 1) ink = 1;
  L.scale = ink;
  L.glyph_h = upx(u, 10);
  L.text_h = L.glyph_h;
  L.gap = upx(u, 8);
  L.bar_h = (int)lround((36.0 * (double)base + 12.0) * g_ui_scale);
  if (L.bar_h > height) L.bar_h = height;
  L.bar_y = height - L.bar_h;
  L.cy = L.bar_y + L.bar_h / 2;

  // Blood-fluid play/pause button: a drop blob floating around this centre. The left
  // margin and the gap before the time readout leave room for splashes/droplets (~2.3 radii).
  L.btn_r = upx(u, 12);
  L.btn_cx = upx(u, 24) + L.btn_r;
  L.btn_cy = L.bar_y + L.bar_h - upx(u, 4) - L.btn_r;
  L.btn_size = 2 * L.btn_r;
  L.btn_x = L.btn_cx - L.btn_r;
  L.btn_y = L.btn_cy - L.btn_r;

  char dur[32];
  format_time(dur, sizeof(dur), duration_ns);
  L.dur_w = text_width(dur, &L);
  L.dur_y = L.cy - L.text_h / 2;

  int tw0 = text_width("0:00", &L);
  L.cur_w = tw0 > L.dur_w ? tw0 : L.dur_w;
  L.cur_y = L.cy - L.text_h / 2;
  L.cur_x = L.btn_cx + (int)lround(2.95 * (double)L.btn_r) + L.gap;

  int label_w = text_width("0.25x", &L);
  L.speed_h = L.text_h + upx(u, 8);
  L.speed_w = speed_pad(&L) * 2 + menu_bullet(&L) + menu_gap(&L) + label_w;
  L.speed_y = L.cy - L.speed_h / 2;
  // Settings ink-stamp button at the far right; speed selector sits to its left.
  L.settings_w = L.speed_h;
  L.settings_h = L.speed_h;
  L.settings_y = L.speed_y;
  L.settings_x = width - upx(u, 10) - L.settings_w;
  L.speed_x = L.settings_x - L.gap - L.speed_w;
  // Mute ink-stamp sits left of the speed selector on the main bar; the volume slider is a
  // vertical flyout above it, hidden until hovered, so no horizontal bar space is reserved.
  L.mute_w = L.speed_h;
  L.mute_h = L.speed_h;
  L.mute_y = L.speed_y;
  L.mute_x = L.speed_x - L.gap - L.mute_w;
  L.vol_w = L.mute_w;
  L.vol_h = upx(u, 66);
  L.vol_x = L.mute_x + L.mute_w / 2 - L.vol_w / 2;
  if (L.vol_x < 2) L.vol_x = 2;
  if (L.vol_x + L.vol_w > width - 2) L.vol_x = width - 2 - L.vol_w;
  L.vol_y = L.mute_y - L.vol_h + upx(u, 3); // overlaps the speaker stamp slightly (one piece)
  int vol_min_y = upx(u, 4);
  if (L.vol_y < vol_min_y) L.vol_y = vol_min_y;

  L.dur_x = L.mute_x - L.gap - L.dur_w;
  if (L.dur_x < L.cur_x + L.cur_w + L.gap) L.dur_x = L.cur_x + L.cur_w + L.gap;

  // Extra clearance at both ends keeps the glossy drop handle off the time readouts at 0%/100%.
  L.track_x = L.cur_x + L.cur_w + L.gap + upx(u, 2);
  int track_end = L.dur_x - L.gap - upx(u, 2);
  L.track_w = track_end - L.track_x;
  if (L.track_w < 16) L.track_w = 16;
  L.track_h = upx(u, 5);
  if (L.track_h < 3) L.track_h = 3;
  L.track_y = L.cy - L.track_h / 2;
  L.handle_r = upx(u, 4);
  if (L.handle_r < 3) L.handle_r = 3;
  (void)speed_milli;
  return L;
}

// Vertical volume flyout track geometry (inside the popup panel above the mute stamp).
static int vol_pad_px(const BpUiLayout *L) {
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  return upx(u, 5);
}
static int vol_head_px(const BpUiLayout *L) { // extra headroom for the drop-handle tip at 100%
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  return upx(u, 6);
}
double bp_ui_volume_fraction(const BpUiLayout *L, double x, double y) {
  (void)x;
  if (!L) return 0.0;
  double top = (double)(L->vol_y + vol_pad_px(L) + vol_head_px(L));
  double bot = (double)(L->vol_y + L->vol_h - vol_pad_px(L));
  if (bot <= top) return 0.0;
  double f = (bot - y) / (bot - top);
  if (f < 0.0) f = 0.0;
  if (f > 1.0) f = 1.0;
  return f;
}

// Sticky margin around the open flyout + speaker stamp (~14 px at 720p): the pointer has to
// move this far away before the vertical volume popup hides.
int bp_ui_volume_hover_zone(const BpUiLayout *L, double x, double y) {
  if (!L) return 0;
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  double pad = (double)upx(u, 10);
  double x0 = (double)L->vol_x - pad;
  double x1 = (double)(L->vol_x + L->vol_w) + pad;
  if ((double)L->mute_x - pad < x0) x0 = (double)L->mute_x - pad;
  if ((double)(L->mute_x + L->mute_w) + pad > x1) x1 = (double)(L->mute_x + L->mute_w) + pad;
  double y0 = (double)L->vol_y - pad;
  double y1 = (double)(L->mute_y + L->mute_h) + pad;
  return x >= x0 && x <= x1 && y >= y0 && y <= y1;
}

BpUiMenu bp_ui_menu(const BpUiLayout *L) {
  BpUiMenu M;
  memset(&M, 0, sizeof(M));
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  M.count = BP_UI_SPEED_COUNT;
  M.item_h = upx(u, 20);
  M.pad = upx(u, 4);
  int label_w = text_width("0.25x", L);
  M.w = menu_pad_x(L) * 2 + menu_bullet(L) + menu_gap(L) + label_w;
  if (M.w < L->speed_w) M.w = L->speed_w;
  M.h = M.count * M.item_h + 2 * M.pad;
  M.x = L->speed_x + L->speed_w - M.w;
  if (M.x < upx(u, 4)) M.x = upx(u, 4);
  M.y = L->speed_y - upx(u, 6) - M.h;
  if (M.y < upx(u, 4)) M.y = upx(u, 4);
  return M;
}

static const char *BP_UI_CTX_LABELS[BP_UI_CTX_COUNT] = {
    "PLAY / PAUSE", "MUTE", "NEXT TRACK", "AUDIO TRACK", "SUBTITLES", "FULLSCREEN", "SETTINGS"};

BpUiContext bp_ui_context(const BpUiLayout *L, double px, double py) {
  BpUiContext C;
  memset(&C, 0, sizeof(C));
  if (!L) return C;
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  C.count = BP_UI_CTX_COUNT;
  C.pad = upx(u, 4);
  C.item_h = upx(u, 18);
  int maxw = 0;
  for (int i = 0; i < BP_UI_CTX_COUNT; i++) {
    int tw = (int)ceil(text_width_px(BP_UI_CTX_LABELS[i], L->glyph_h) - 1e-9);
    if (tw > maxw) maxw = tw;
  }
  C.w = maxw + 2 * upx(u, 8) + menu_bullet(L) + menu_gap(L);
  if (C.w < upx(u, 120)) C.w = upx(u, 120);
  C.h = C.count * C.item_h + 2 * C.pad;
  int margin = upx(u, 4);
  C.x = (int)lround(px);
  C.y = (int)lround(py);
  if (C.x + C.w > L->width - margin) C.x = L->width - margin - C.w;
  if (C.y + C.h > L->height - margin) C.y = L->height - margin - C.h;
  if (C.x < margin) C.x = margin;
  if (C.y < margin) C.y = margin;
  return C;
}

int bp_ui_context_item_at(const BpUiContext *C, double x, double y) {
  if (!C) return -1;
  if (x < C->x || x >= C->x + C->w || y < C->y + C->pad || y >= C->y + C->h - C->pad)
    return -1;
  int i = (int)((y - (C->y + C->pad)) / C->item_h);
  if (i < 0 || i >= C->count) return -1;
  return i;
}

BpUiSettingsPanel bp_ui_settings(const BpUiLayout *L) {
  BpUiSettingsPanel P;
  memset(&P, 0, sizeof(P));
  if (L->width <= 0 || L->height <= 0) return P;
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  P.pad = upx(u, 12);
  P.row_h = L->text_h + upx(u, 12);
  P.btn_gap = upx(u, 4);
  P.btn_size = L->text_h + upx(u, 6);
  int max_btn = P.row_h - upx(u, 4);
  if (P.btn_size > max_btn) P.btn_size = max_btn;
  if (P.btn_size < 6) P.btn_size = 6;
  P.header_h = L->text_h + upx(u, 14);
  P.footer_h = P.row_h;
  P.w = upx(u, 300);
  int max_w = L->width - 2 * (L->width > 16 ? 3 : 0);
  if (P.w > max_w) P.w = max_w;
  if (P.w < 1) P.w = 1;
  P.h = P.pad + P.header_h + BP_UI_SETTINGS_ROWS * P.row_h + upx(u, 6) + P.footer_h + P.pad;
  P.x = (L->width - P.w) / 2;
  if (P.x < 0) P.x = 0;
  P.y = L->bar_y - upx(u, 14) - P.h;
  int min_y = upx(u, 6);
  if (P.y < min_y) P.y = min_y;
  P.header_y = P.y + P.pad;
  int rows_top = P.header_y + P.header_h;
  for (int i = 0; i < BP_UI_SETTINGS_ROWS; i++) P.row_y[i] = rows_top + i * P.row_h;
  P.minus_x = P.x + P.w - P.pad - 2 * P.btn_size - P.btn_gap;
  P.footer_y = rows_top + BP_UI_SETTINGS_ROWS * P.row_h + upx(u, 6);
  int close_pad = upx(u, 10);
  P.close_w = text_width("CLOSE", L) + 2 * close_pad;
  if (P.close_w > P.w - 2 * P.pad) P.close_w = P.w - 2 * P.pad;
  if (P.close_w < 8) P.close_w = 8;
  P.close_h = P.row_h - upx(u, 2);
  if (P.close_h < L->text_h + 2) P.close_h = L->text_h + 2;
  P.close_x = P.x + P.w - P.pad - P.close_w;
  P.close_y = P.footer_y + (P.footer_h - P.close_h) / 2;
  return P;
}

int bp_ui_menu_item_at(const BpUiLayout *L, double x, double y) {
  BpUiMenu M = bp_ui_menu(L);
  if (x < M.x || x >= M.x + M.w || y < M.y + M.pad || y >= M.y + M.h - M.pad) return -1;
  int i = (int)((y - (M.y + M.pad)) / M.item_h);
  if (i < 0 || i >= M.count) return -1;
  return i;
}

int bp_ui_settings_hit(const BpUiLayout *L, double x, double y) {
  BpUiSettingsPanel P = bp_ui_settings(L);
  if (x < P.x || x >= P.x + P.w || y < P.y || y >= P.y + P.h)
    return BP_UI_SETTINGS_HIT_NONE;
  if (x >= P.close_x && x < P.close_x + P.close_w && y >= P.close_y &&
      y < P.close_y + P.close_h)
    return BP_UI_SETTINGS_HIT_CLOSE;
  for (int i = 0; i < BP_UI_SETTINGS_ROWS; i++) {
    if (y < P.row_y[i] || y >= P.row_y[i] + P.row_h) continue;
    int by = P.row_y[i] + (P.row_h - P.btn_size) / 2;
    int plus_x = P.minus_x + P.btn_size + P.btn_gap;
    if (y >= by && y < by + P.btn_size) {
      if (x >= P.minus_x && x < P.minus_x + P.btn_size)
        return BP_UI_SETTINGS_HIT_UI_MINUS + 2 * i;
      if (x >= plus_x && x < plus_x + P.btn_size)
        return BP_UI_SETTINGS_HIT_UI_PLUS + 2 * i;
    }
    return BP_UI_SETTINGS_HIT_PANEL;
  }
  return BP_UI_SETTINGS_HIT_PANEL;
}

static double clamp01(double v) {
  if (v < 0.0) return 0.0;
  if (v > 1.0) return 1.0;
  return v;
}

int bp_ui_hit(const BpUiLayout *L, double x, double y, double *fraction) {
  if (L->width <= 0 || L->height <= 0) return BP_UI_HIT_NONE;
  if (y < 0 || y >= L->height || x < 0 || x >= L->width) return BP_UI_HIT_NONE;
  // Settings button (far right, takes priority over the timeline band).
  if (x >= L->settings_x - 2 && x <= L->settings_x + L->settings_w + 2 &&
      y >= L->settings_y - 2 && y <= L->settings_y + L->settings_h + 2) {
    return BP_UI_HIT_SETTINGS;
  }
  // Speed button (takes priority over the timeline band).
  if (x >= L->speed_x - 2 && x <= L->speed_x + L->speed_w + 2 && y >= L->speed_y - 2 &&
      y <= L->speed_y + L->speed_h + 2) {
    return BP_UI_HIT_SPEED;
  }
  // Mute stamp button.
  if (x >= L->mute_x - 2 && x <= L->mute_x + L->mute_w + 2 && y >= L->mute_y - 2 &&
      y <= L->mute_y + L->mute_h + 2) {
    return BP_UI_HIT_MUTE;
  }
  // Vertical volume flyout above the mute stamp (the window only opens/drags it when the
  // flyout is already revealed by hovering the speaker icon).
  if (x >= L->vol_x - 2 && x <= L->vol_x + L->vol_w + 2 && y >= L->vol_y - 2 &&
      y <= L->vol_y + L->vol_h + 2) {
    if (fraction) *fraction = bp_ui_volume_fraction(L, x, y);
    return BP_UI_HIT_VOLUME;
  }
  // Play/pause blood drop: circle plus apex region.
  double dx = x - L->btn_cx, dy = y - L->btn_cy;
  double br = L->btn_r + 7.0;
  if (dx * dx + dy * dy <= br * br) return BP_UI_HIT_PLAY;
  if (fabs(dx) <= L->btn_r * 0.75 &&
      y >= L->btn_cy - 1.8 * L->btn_r && y <= L->btn_cy)
    return BP_UI_HIT_PLAY;
  // Timeline / volume slider: the bar plus a taller grab band (scaled with the controls).
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  int min_track = upx(u, 20);
  double band = (L->track_h > min_track ? L->track_h : min_track) + (double)upx(u, 10);
  if (L->track_w > 0 && x >= L->track_x - 4 && x <= L->track_x + L->track_w + 4 &&
      y >= L->cy - band && y <= L->cy + band) {
    if (fraction) *fraction = clamp01((x - L->track_x) / (double)L->track_w);
    return BP_UI_HIT_TIMELINE;
  }
  return BP_UI_HIT_VIDEO;
}

// --- pixel helpers --------------------------------------------------------------------

static inline void blend_px(uint8_t *p, uint8_t r, uint8_t g, uint8_t b, uint32_t a) {
  if (a >= 255) {
    if (g_premult) {
      p[0] = r;
      p[1] = g;
      p[2] = b;
    } else {
      p[0] = b;
      p[1] = g;
      p[2] = r;
    }
    p[3] = 255;
    return;
  }
  if (a == 0) return;
  if (g_premult) {
    // Premultiplied RGBA overlay for GPU upload (R,G,B,A; p[3] = alpha).
    unsigned da = p[3];
    unsigned na = a + (da * (255 - a)) / 255;
    p[0] = (uint8_t)((r * a + p[0] * (255 - a)) / 255);
    p[1] = (uint8_t)((g * a + p[1] * (255 - a)) / 255);
    p[2] = (uint8_t)((b * a + p[2] * (255 - a)) / 255);
    p[3] = (uint8_t)(na > 255 ? 255 : na);
    return;
  }
  // p is B,G,R,X on little-endian XRGB8888 shm buffers.
  p[0] = (uint8_t)((b * a + p[0] * (255 - a)) / 255);
  p[1] = (uint8_t)((g * a + p[1] * (255 - a)) / 255);
  p[2] = (uint8_t)((r * a + p[2] * (255 - a)) / 255);
  p[3] = 255;
}

static void fill_rect(uint8_t *buf, int stride, int x, int y, int w, int h, uint8_t r, uint8_t g,
                      uint8_t b, uint8_t a) {
  if (w <= 0 || h <= 0) return;
  for (int row = y; row < y + h; row++) {
    uint8_t *p = buf + (size_t)row * (size_t)stride + (size_t)x * 4;
    for (int col = 0; col < w; col++, p += 4) blend_px(p, r, g, b, a);
  }
}

static void fill_round_rect(uint8_t *buf, int stride, int x, int y, int w, int h, int radius,
                            uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  if (w <= 0 || h <= 0) return;
  int maxr = (w < h ? w : h) / 2;
  if (radius > maxr) radius = maxr;
  if (radius <= 0) {
    fill_rect(buf, stride, x, y, w, h, r, g, b, a);
    return;
  }
  for (int row = 0; row < h; row++) {
    double dy = 0.0;
    int inset = 0;
    if (row < radius)
      dy = radius - row - 0.5;
    else if (row >= h - radius)
      dy = row - (h - radius) + 0.5;
    if (dy > 0.0) {
      double d = radius * radius - dy * dy;
      double root = d > 0.0 ? sqrt(d) : 0.0;
      inset = (int)(radius - root + 0.5);
    }
    fill_rect(buf, stride, x + inset, y + row, w - 2 * inset, 1, r, g, b, a);
  }
}

static void fill_circle(uint8_t *buf, int stride, double cx, double cy, double radius, uint8_t r,
                        uint8_t g, uint8_t b, uint8_t a) {
  int y0 = (int)floor(cy - radius), y1 = (int)ceil(cy + radius);
  for (int y = y0; y <= y1; y++) {
    double dy = y + 0.5 - cy;
    double d = radius * radius - dy * dy;
    if (d < 0.0) continue;
    double dx = sqrt(d);
    double l = cx - dx, rr = cx + dx;
    int xa = (int)floor(l), xb = (int)ceil(rr) - 1;
    for (int x = xa; x <= xb; x++) {
      double cov = fmin((double)(x + 1), rr) - fmax((double)x, l);
      if (cov <= 0.0) continue;
      if (cov > 1.0) cov = 1.0;
      blend_px(buf + (size_t)y * (size_t)stride + (size_t)x * 4, r, g, b,
               (uint32_t)lround((double)a * cov));
    }
  }
}

// Blood-drop silhouette from the site's lockup: an apex tangent to a circle. `cy` is the
// circle centre; the drop total height is ~2.8 * r.
static void fill_drop(uint8_t *buf, int stride, double cx, double cy, double r, uint8_t red,
                      uint8_t green, uint8_t blue, uint8_t a) {
  if (r <= 0.0) return;
  const double apex = 1.8 * r;
  int y0 = (int)floor(cy - apex), y1 = (int)ceil(cy + r);
  for (int y = y0; y <= y1; y++) {
    double yr = (y + 0.5) - cy;
    double hw;
    if (yr < -0.5556 * r)
      hw = (yr + apex) * 0.6682;
    else
      hw = sqrt(fmax(0.0, r * r - yr * yr));
    if (hw <= 0.0) continue;
    double l = cx - hw, rr = cx + hw;
    int xa = (int)floor(l), xb = (int)ceil(rr) - 1;
    for (int x = xa; x <= xb; x++) {
      double cov = fmin((double)(x + 1), rr) - fmax((double)x, l);
      if (cov <= 0.0) continue;
      if (cov > 1.0) cov = 1.0;
      blend_px(buf + (size_t)y * (size_t)stride + (size_t)x * 4, red, green, blue,
               (uint32_t)lround((double)a * cov));
    }
  }
}

static double hash_sign(int x, int seed) {
  double v = sin((double)(x * 131 + seed * 977) * 0.0129898) * 43758.5453;
  return v - floor(v);
}

// Deterministic ink displacement, like the site's feTurbulence + feDisplacementMap filters.
static double ink_wave(int x, int seed) {
  return sin((double)x * 0.13 + (double)seed * 1.7) * 0.58 +
         sin((double)x * 0.41 + (double)seed * 4.3) * 0.42;
}

static int ink_dy(int x, int seed, int s) {
  int amp = s;
  int v = (int)lround(ink_wave(x, seed) * (0.62 * (double)s));
  if (v > amp) v = amp;
  if (v < -amp) v = -amp;
  return v;
}

// Rough ink-stamp rectangle: ragged top/bottom edges per column plus slightly chewed corners.
static void fill_ink_rect(uint8_t *buf, int stride, int x, int y, int w, int h, uint8_t r,
                          uint8_t g, uint8_t b, uint8_t a, int s, int seed) {
  if (w <= 0 || h <= 0) return;
  if (s < 1) s = 1;
  for (int col = 0; col < w; col++) {
    int xpix = x + col;
    int top = y + ink_dy(xpix, seed, s);
    int bot = y + h + ink_dy(xpix, seed + 37, s);
    if (col < s) top += 1 + (int)(hash_sign(xpix, seed) > 0.55 ? s / 2 : 0);
    if (col >= w - s) bot -= 1 + (int)(hash_sign(xpix, seed + 11) > 0.55 ? s / 2 : 0);
    if (bot <= top) bot = top + 1;
    fill_rect(buf, stride, xpix, top, 1, bot - top, r, g, b, a);
  }
}

// Rasterize Anton glyph alpha masks (64-row design bitmap, area-averaged box filter) into
// the current glyph cell height. This keeps real Anton letterforms at fractional UI scales
// with smooth antialiasing and no runtime font engine.
static void draw_text_sized(uint8_t *buf, int stride, int x, int y, const char *text,
                            int glyph_h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  if (!buf || !text || glyph_h <= 0) return;
  double scale = (double)glyph_h / (double)BP_UI_GLYPH_ROWS;
  double inv_scale = 1.0 / scale;
  double area = inv_scale * inv_scale;
  double pen = (double)x;
  for (const char *c = text; *c; c++) {
    const BpUiGlyphMask *gm = glyph_for(*c);
    if (!gm) continue;
    double adv = (double)gm->advance_units * (double)glyph_h / BP_UI_GLYPH_SPAN_UNITS;
    int sw = gm->width, sh = gm->rows;
    if (!gm->alpha || sw <= 0 || sh <= 0) {
      pen += adv;
      continue;
    }
    int tw = (int)lround((double)sw * scale);
    if (tw < 1) tw = 1;
    int gx = (int)lround(pen);
    for (int ty = 0; ty < glyph_h; ty++) {
      double sy0 = (double)ty * inv_scale, sy1 = (double)(ty + 1) * inv_scale;
      int iy0 = (int)floor(sy0), iy1 = (int)ceil(sy1);
      if (iy0 < 0) iy0 = 0;
      if (iy1 > sh) iy1 = sh;
      for (int tx = 0; tx < tw; tx++) {
        double sx0 = (double)tx * inv_scale, sx1 = (double)(tx + 1) * inv_scale;
        int ix0 = (int)floor(sx0), ix1 = (int)ceil(sx1);
        if (ix0 < 0) ix0 = 0;
        if (ix1 > sw) ix1 = sw;
        double sum = 0.0;
        for (int sy = iy0; sy < iy1; sy++) {
          double wy = fmin(sy1, (double)(sy + 1)) - fmax(sy0, (double)sy);
          if (wy <= 0.0) continue;
          const uint8_t *row = gm->alpha + (size_t)sy * (size_t)sw;
          for (int sx = ix0; sx < ix1; sx++) {
            double wx = fmin(sx1, (double)(sx + 1)) - fmax(sx0, (double)sx);
            if (wx <= 0.0) continue;
            sum += (double)row[sx] * wx * wy;
          }
        }
        if (sum <= 0.0) continue;
        double cov = sum / area;
        if (cov > 255.0) cov = 255.0;
        uint32_t aa = (uint32_t)lround((double)a * cov / 255.0);
        if (aa == 0) continue;
        blend_px(buf + (size_t)(y + ty) * (size_t)stride + (size_t)(gx + tx) * 4, r, g, b, aa);
      }
    }
    pen += adv;
  }
}

static void draw_text(uint8_t *buf, int stride, int x, int y, const char *text,
                      const BpUiLayout *L, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  draw_text_sized(buf, stride, x, y, text, L->glyph_h, r, g, b, a);
}

static void draw_text_centered(uint8_t *buf, int stride, int cx, int cy, const char *text,
                               const BpUiLayout *L, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  int tw = text_width(text, L);
  draw_text(buf, stride, cx - tw / 2, cy - L->text_h / 2, text, L, r, g, b, a);
}

static void draw_drop_bullet(uint8_t *buf, int stride, double cx, double cy, double r, int ink) {
  uint8_t R = ink ? BP_INK_R : BP_BLOOD_R;
  uint8_t G = ink ? BP_INK_G : BP_BLOOD_G;
  uint8_t B = ink ? BP_INK_B : BP_BLOOD_B;
  fill_drop(buf, stride, cx, cy, r, R, G, B, 250);
}

// --- floating blood-fluid play button -------------------------------------------------
//
// The play button is a small 2D liquid: a main metaball blob (body + tapered drop tip), a
// stretchy neck when pulled, five floating satellite droplets and ballistic splash droplets.
// It is simulated in button-radius units (so it scales with the UI) and rasterized as a
// metaball field: click/press splashes, holding pulls the blob toward the pointer with a
// spring, releasing lets it wobble back. No GPU shader or extra dependency needed.

#define BP_FLUID_STAGE 3.0
#define BP_FLUID_GRID 96
#define BP_FLUID_DROPS 24
#define BP_FLUID_SATS 6
#define BP_FLUID_CHAIN 5
#define BP_FLUID_MAX_BLOBS 48

typedef struct {
  double x, y, vx, vy, life, max_life, r;
  int active;
} BpFluidDrop;

typedef struct {
  double x, y, r;
} BpFluidBlob;

typedef struct {
  int inited;
  double bx, by, bvx, bvy; // main blob offset from home (button radii) + velocity
  int grab;                // pointer holds the play button / pulls the blob
  double gx, gy;           // pull target offset (button radii)
  double heat;             // 0..1 hover/splash/stretch energy (wobble + animation)
  int hover;
  double time;
  double sat_phase[BP_FLUID_SATS], sat_speed[BP_FLUID_SATS];
  double sat_dist[BP_FLUID_SATS], sat_rad[BP_FLUID_SATS];
  BpFluidDrop drops[BP_FLUID_DROPS];
  int splash_pending;      // splash droplets still queued (emitted gradually, not all at once)
  double splash_timer;     // seconds until the next droplet emerges
  double swell, swell_v;   // volume pulse spring (liquid bulges/ripples after a press)
  uint64_t last_ns;
  unsigned click_seed;
} BpFluidState;

static BpFluidState g_fluid;
static double g_fluid_grid[BP_FLUID_GRID * BP_FLUID_GRID];

static double clampd(double v, double lo, double hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static double fluid_rand(unsigned *s) {
  *s = *s * 1664525u + 1013904223u;
  return (double)((*s >> 8) & 0xffffffu) / 16777216.0;
}

static void fluid_init(void) {
  if (g_fluid.inited) return;
  memset(&g_fluid, 0, sizeof(g_fluid));
  static const double phases[BP_FLUID_SATS] = {0.25, 1.55, 2.75, 4.10, 5.30, 0.95};
  static const double speeds[BP_FLUID_SATS] = {0.55, -0.42, 0.48, -0.62, 0.36, 0.33};
  static const double dists[BP_FLUID_SATS] = {1.24, 1.48, 1.12, 1.58, 1.32, 1.54};
  static const double rads[BP_FLUID_SATS] = {0.21, 0.14, 0.18, 0.12, 0.22, 0.13};
  for (int i = 0; i < BP_FLUID_SATS; i++) {
    g_fluid.sat_phase[i] = phases[i];
    g_fluid.sat_speed[i] = speeds[i];
    g_fluid.sat_dist[i] = dists[i];
    g_fluid.sat_rad[i] = rads[i];
  }
  g_fluid.click_seed = 0x9e3779b9u;
  g_fluid.inited = 1;
}

void bp_ui_fluid_reset(void) {
  memset(&g_fluid, 0, sizeof(g_fluid));
  fluid_init();
}

void bp_ui_fluid_step(double dt) {
  fluid_init();
  if (!(dt > 0.0)) return;
  if (dt > 0.1) dt = 0.1;
  g_fluid.time += dt;

  // Spring the main blob toward the pull target (or home when released). Underdamped so
  // release gives a liquid wobble before settling.
  double tx = g_fluid.grab ? g_fluid.gx : 0.0;
  double ty = g_fluid.grab ? g_fluid.gy : 0.0;
  const double k = 150.0, c = 14.0;
  g_fluid.bvx += ((tx - g_fluid.bx) * k - g_fluid.bvx * c) * dt;
  g_fluid.bvy += ((ty - g_fluid.by) * k - g_fluid.bvy * c) * dt;
  g_fluid.bx += g_fluid.bvx * dt;
  g_fluid.by += g_fluid.bvy * dt;
  // Keep the blob (and its attached lobe) inside the reserved stage even during spring
  // overshoot, so the liquid is never clipped by the render box or time readout gap.
  double bd = sqrt(g_fluid.bx * g_fluid.bx + g_fluid.by * g_fluid.by);
  if (bd > 1.15) {
    g_fluid.bx *= 1.15 / bd;
    g_fluid.by *= 1.15 / bd;
  }

  // Volume pulse: a press/release kicks this soft, viscous spring (w0 ~3.7 rad/s, damped),
  // so the blob swells slowly and relaxes over ~1 s instead of flickering big/small.
  g_fluid.swell_v += (-g_fluid.swell * 14.0 - g_fluid.swell_v * 6.4) * dt;
  g_fluid.swell += g_fluid.swell_v * dt;
  g_fluid.swell = clampd(g_fluid.swell, -0.45, 0.75);

  // Energy follows its target smoothly (hover/grab/stretch), so wobble builds up over time.
  double target_heat = g_fluid.grab ? 0.55 : (g_fluid.hover ? 0.36 : 0.0);
  target_heat += 0.40 * fabs(g_fluid.swell);
  g_fluid.heat += (target_heat - g_fluid.heat) * fmin(1.0, dt * 4.5);
  g_fluid.heat = clampd(g_fluid.heat, 0.0, 1.0);

  // Emit queued splash droplets gradually: one every ~14–26 ms, each emerging from the
  // surface, growing from a tiny bead and then flying/fading under gravity and drag.
  if (g_fluid.splash_pending > 0) {
    g_fluid.splash_timer -= dt;
    while (g_fluid.splash_timer <= 0.0 && g_fluid.splash_pending > 0) {
      BpFluidDrop *d = NULL;
      for (int i = 0; i < BP_FLUID_DROPS; i++) {
        if (!g_fluid.drops[i].active) {
          d = &g_fluid.drops[i];
          break;
        }
      }
      if (!d) {
        g_fluid.splash_pending = 0;
        break;
      }
      unsigned seed = g_fluid.click_seed;
      double ang = fluid_rand(&seed) * 6.283185307179586;
      double sp = 1.5 + fluid_rand(&seed) * 1.3;
      double start = 0.70 + fluid_rand(&seed) * 0.10;
      d->x = g_fluid.bx + cos(ang) * start;
      d->y = g_fluid.by + sin(ang) * start - 0.18;
      d->vx = cos(ang) * sp;
      d->vy = sin(ang) * sp - 0.85;
      d->max_life = 0.62 + fluid_rand(&seed) * 0.42;
      d->life = d->max_life;
      d->r = 0.12 + fluid_rand(&seed) * 0.13;
      d->active = 1;
      g_fluid.click_seed = seed;
      g_fluid.splash_pending--;
      g_fluid.splash_timer += 0.014 + fluid_rand(&seed) * 0.012;
    }
  }

  // Ballistic splash droplets.
  for (int i = 0; i < BP_FLUID_DROPS; i++) {
    BpFluidDrop *d = &g_fluid.drops[i];
    if (!d->active) continue;
    d->life -= dt;
    if (d->life <= 0.0) {
      d->active = 0;
      continue;
    }
    d->vy += 5.0 * dt; // gravity (y is down)
    double drag = exp(-1.15 * dt);
    d->vx *= drag;
    d->vy *= drag;
    d->x += d->vx * dt;
    d->y += d->vy * dt;
    if (fabs(d->x) > BP_FLUID_STAGE - 0.18 || fabs(d->y) > BP_FLUID_STAGE - 0.18)
      d->active = 0;
  }
}

void bp_ui_play_press(double dx_r, double dy_r) {
  fluid_init();
  double rad = sqrt(dx_r * dx_r + dy_r * dy_r);
  if (rad > 1.15) {
    dx_r *= 1.15 / rad;
    dy_r *= 1.15 / rad;
  }
  g_fluid.grab = 1;
  g_fluid.gx = dx_r;
  g_fluid.gy = dy_r;
  g_fluid.hover = 1;
  g_fluid.last_ns = 0;
  // Kicks that unwind over time: a volume pulse, a queued staggered splash (12 beads emitted
  // over ~0.2 s) and the gentle pull spring. Nothing changes to full size on the click frame.
  g_fluid.swell_v += 2.9;
  if (g_fluid.splash_pending < BP_FLUID_DROPS - 12)
    g_fluid.splash_pending += 12;
  else
    g_fluid.splash_pending = BP_FLUID_DROPS;
  if (g_fluid.splash_timer <= 0.0) g_fluid.splash_timer = 0.025;
}

void bp_ui_play_move(double dx_r, double dy_r) {
  if (!g_fluid.grab) return;
  double rad = sqrt(dx_r * dx_r + dy_r * dy_r);
  if (rad > 1.15) {
    dx_r *= 1.15 / rad;
    dy_r *= 1.15 / rad;
  }
  g_fluid.gx = dx_r;
  g_fluid.gy = dy_r;
}

void bp_ui_play_release(void) {
  if (!g_fluid.grab) return;
  g_fluid.grab = 0;
  g_fluid.hover = 0; // next draw re-seeds hover if the pointer is still over the button
  double st = sqrt(g_fluid.bx * g_fluid.bx + g_fluid.by * g_fluid.by);
  if (st > 0.12) g_fluid.swell_v += 0.9 * fmin(1.0, st); // soft elastic recoil pulse
}

int bp_ui_fluid_animating(void) {
  fluid_init();
  if (g_fluid.grab || g_fluid.hover) return 1;
  if (g_fluid.splash_pending > 0) return 1;
  if (g_fluid.heat > 0.02) return 1;
  if (fabs(g_fluid.swell) + fabs(g_fluid.swell_v) > 0.015) return 1;
  if (fabs(g_fluid.bx) + fabs(g_fluid.by) + fabs(g_fluid.bvx) + fabs(g_fluid.bvy) > 0.015)
    return 1;
  for (int i = 0; i < BP_FLUID_DROPS; i++) {
    if (g_fluid.drops[i].active) return 1;
  }
  return 0;
}

static void fluid_advance_wall(void) {
  fluid_init();
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return;
  uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
  if (g_fluid.last_ns == 0) {
    g_fluid.last_ns = now;
    return;
  }
  if (now <= g_fluid.last_ns) return;
  double dt = (double)(now - g_fluid.last_ns) / 1e9;
  g_fluid.last_ns = now;
  if (dt > 0.05) dt = 0.05;
  bp_ui_fluid_step(dt);
}

static double fluid_hash(int x, int y, unsigned seed) {
  uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + seed * 2246822519u;
  h = (h ^ (h >> 13)) * 1274126177u;
  h ^= h >> 16;
  return (double)(h & 0xffffffu) / 16777215.0;
}

// Glossy liquid shading inspired by the site's finale shader: deep wine shadow -> bright
// blood red, luminous rim/crest, sharp + broad paper-coloured specular from the upper-left,
// and granular stipple sparkles inside the liquid.
static void fluid_shade(double nx, double ny, double nz, double grain, uint8_t *orr,
                        uint8_t *ogg, uint8_t *obb) {
  double dif = nx * (-0.42) + ny * (-0.68) + nz * 0.60;
  if (dif < 0.0) dif = 0.0;
  double sun = clampd(dif, 0.0, 1.0);
  double rim = pow(1.0 - clampd(nz, 0.0, 1.0), 2.0);
  double ruby = 0.36 + 0.60 * sun * sun + 0.44 * rim +
                0.18 * pow(fmax(0.0, nx * 0.36 + ny * 0.91), 3.0);
  double t = clampd(ruby, 0.0, 1.25);
  double tc = clampd(t, 0.0, 1.0);
  double r = 52.0 + (242.0 - 52.0) * tc;
  double g = 5.0 + (24.0 - 5.0) * tc;
  double b = 15.0 + (48.0 - 15.0) * tc;
  double crest = pow(1.0 - clampd(nz, 0.0, 1.0), 1.35) * (0.35 + 0.65 * sun);
  r += 55.0 * crest;
  g += 10.0 * crest;
  b += 12.0 * crest;
  // Half vector for light from the upper-left/front and the viewer straight on.
  double ndh = nx * (-0.2348) + ny * (-0.3802) + nz * 0.8946;
  if (ndh < 0.0) ndh = 0.0;
  double spec = pow(ndh, 42.0);
  double sheen = pow(ndh, 7.0) * 0.40;
  double gl = clampd(spec * 1.55 + sheen * 0.55, 0.0, 1.0);
  r += (247.0 - r) * gl;
  g += (238.0 - g) * gl;
  b += (228.0 - b) * gl;
  double spk = clampd((grain - 0.66) / 0.34, 0.0, 1.0);
  spk *= spk;
  double amt = spk * (0.32 + 0.58 * sun) * (1.0 - 0.55 * clampd(spec, 0.0, 1.0));
  r += (252.0 - r) * amt * 0.85;
  g += (150.0 - g) * amt * 0.85;
  b += (158.0 - b) * amt * 0.85;
  double dk = 0.93 + 0.13 * grain;
  r *= dk;
  g *= dk;
  b *= dk;
  *orr = (uint8_t)lround(clampd(r, 0.0, 255.0));
  *ogg = (uint8_t)lround(clampd(g, 0.0, 255.0));
  *obb = (uint8_t)lround(clampd(b, 0.0, 255.0));
}

static void fluid_draw_sphere(uint8_t *buf, int stride, int w, int h, double cx, double cy,
                              double rad, int seed) {
  if (rad < 0.55) return;
  int x0 = (int)floor(cx - rad - 1.0), x1 = (int)ceil(cx + rad + 1.0);
  int y0 = (int)floor(cy - rad - 1.0), y1 = (int)ceil(cy + rad + 1.0);
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= w) x1 = w - 1;
  if (y1 >= h) y1 = h - 1;
  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      double nx = ((double)px + 0.5 - cx) / rad;
      double ny = ((double)py + 0.5 - cy) / rad;
      double d2 = nx * nx + ny * ny;
      if (d2 >= 1.0 + 1.0 / rad) continue;
      double dist = sqrt(d2);
      double cov = clampd((1.0 - dist) * rad + 0.5, 0.0, 1.0);
      if (cov <= 0.0) continue;
      double nz = sqrt(fmax(0.0, 1.0 - d2));
      double grain = fluid_hash(px, py, (unsigned)seed);
      uint8_t r, g, b;
      fluid_shade(nx, ny, nz, grain, &r, &g, &b);
      if (rad < 2.2) { // tiny drops keep a bright ruby core/glint instead of going wine-dark
        double k = clampd(1.0 - rad / 2.2, 0.0, 1.0);
        double boost = 0.30 + 0.45 * k;
        double glint = fmax(0.0, -nx - ny);
        r = (uint8_t)lround(clampd((double)r + (248.0 - (double)r) * boost * (0.30 + 0.45 * glint), 0.0, 255.0));
        g = (uint8_t)lround(clampd((double)g + (110.0 - (double)g) * boost * (0.20 + 0.40 * glint), 0.0, 255.0));
        b = (uint8_t)lround(clampd((double)b + (120.0 - (double)b) * boost * (0.20 + 0.40 * glint), 0.0, 255.0));
      }
      uint32_t aa = (uint32_t)lround(cov * 252.0);
      if (aa == 0) continue;
      blend_px(buf + (size_t)py * (size_t)stride + (size_t)px * 4, r, g, b, aa);
    }
  }
}

static int fluid_collect_body(BpFluidBlob *out, int maxn) {
  int n = 0;
  double bx = g_fluid.bx, by = g_fluid.by, t = g_fluid.time;
  double heat = clampd(g_fluid.heat, 0.0, 1.0);
  double wob = 0.03 + 0.13 * heat;
  double lean = bx * 0.55 + sin(t * 2.2) * wob + g_fluid.bvx * 0.05;
  double st = sqrt(bx * bx + by * by);
#define BP_FLUID_ADD(xx, yy, rr)                                                                    \
  do {                                                                                             \
    if (n < maxn) out[n++] = (BpFluidBlob){(xx), (yy), (rr)};                                      \
  } while (0)
  if (st > 0.06) {
    double nx = -by / st, ny = bx / st;
    for (int i = 1; i <= BP_FLUID_CHAIN; i++) {
      double f = (double)i / (double)(BP_FLUID_CHAIN + 2);
      double bend = sin(t * 5.0 + f * 4.0) * 0.10 * st + 0.06 * st * sin(3.14159265 * f);
      BP_FLUID_ADD(bx * f + nx * bend, by * f + ny * bend, 0.20 + 0.62 * f);
    }
  }
  // Organic main blob: round body + a slowly orbiting lobe (kidney/bean liquid) + tapered
  // blood-drop tip that leans with pull velocity and wobbles with heat.
  double lobe_ang = 0.65 + t * 0.22 + g_fluid.bvx * 0.25;
  double swell = clampd(g_fluid.swell, -0.45, 0.75);
  double size = 1.0 + 0.16 * swell + 0.025 * heat; // pulse spring: swells/ripples over time
  double lobe_r = 0.55 * (1.0 + 0.12 * st) * size;
  BP_FLUID_ADD(bx, by, 0.80 * size);
  BP_FLUID_ADD(bx + cos(lobe_ang) * 0.44 * size, by + sin(lobe_ang) * 0.30 * size - 0.08 * size,
               lobe_r);
  BP_FLUID_ADD(bx + lean * 0.72 * size, by - 0.94 * size, 0.42 * size);
  BP_FLUID_ADD(bx + lean * 1.18 * size, by - 1.40 * size + sin(t * 3.4) * wob * 0.30 * size,
               0.22 * size);
#undef BP_FLUID_ADD
  return n;
}

static int fluid_collect_spheres(BpFluidBlob *out, int maxn) {
  int n = 0;
  double bx = g_fluid.bx, by = g_fluid.by, t = g_fluid.time;
  double heat = clampd(g_fluid.heat, 0.0, 1.0);
  double st = sqrt(bx * bx + by * by);
  double os = 1.0 / (1.0 + 0.70 * st);
  for (int i = 0; i < BP_FLUID_SATS && n < maxn; i++) {
    double ang = g_fluid.sat_phase[i] + t * g_fluid.sat_speed[i] * (1.0 + 1.3 * heat);
    double orb = g_fluid.sat_dist[i] * os;
    double px = bx + cos(ang) * orb;
    double py = by + sin(ang) * orb * 0.92 + sin(t * 1.7 + g_fluid.sat_phase[i] * 1.3) * 0.05;
    double rr = g_fluid.sat_rad[i] * (0.88 + 0.22 * sin(t * 2.3 + g_fluid.sat_phase[i]));
    out[n++] = (BpFluidBlob){px, py, rr};
  }
  for (int i = 0; i < BP_FLUID_DROPS && n < maxn; i++) {
    const BpFluidDrop *d = &g_fluid.drops[i];
    if (!d->active) continue;
    double ml = d->max_life > 0.0 ? d->max_life : 1.0;
    double frac = clampd(d->life / ml, 0.0, 1.0);
    double birth = clampd((ml - d->life) / 0.12, 0.0, 1.0);
    birth = birth * birth * (3.0 - 2.0 * birth); // beads emerge/grow over ~120 ms
    out[n++] = (BpFluidBlob){d->x, d->y,
                             d->r * (0.20 + 0.80 * frac) * (0.20 + 0.80 * birth)};
  }
  return n;
}

static double fluid_grid_sample(double gx, double gy) {
  const double n = (double)(BP_FLUID_GRID - 1);
  gx = clampd(gx, 0.0, n);
  gy = clampd(gy, 0.0, n);
  int ix = (int)gx;
  if (ix > BP_FLUID_GRID - 2) ix = BP_FLUID_GRID - 2;
  int iy = (int)gy;
  if (iy > BP_FLUID_GRID - 2) iy = BP_FLUID_GRID - 2;
  double tx = gx - (double)ix, ty = gy - (double)iy;
  const double *r0 = g_fluid_grid + (size_t)iy * BP_FLUID_GRID;
  const double *r1 = r0 + BP_FLUID_GRID;
  double f0 = r0[ix] * (1.0 - tx) + r0[ix + 1] * tx;
  double f1 = r1[ix] * (1.0 - tx) + r1[ix + 1] * tx;
  return f0 * (1.0 - ty) + f1 * ty;
}

// Signed distance (px, negative inside) to the play triangle or pause bars around the blob
// centre; used to punch the play/pause glyph out of the liquid as a hole.
static double fluid_icon_sd(double dx, double dy, double hr, int playing) {
  if (playing) {
    double bw = hr * 0.30, bh = hr * 0.90, gap = hr * 0.24;
    double off = gap * 0.5 + bw * 0.5;
    double qx = fabs(fabs(dx) - off) - bw * 0.5;
    double qy = fabs(dy) - bh * 0.5;
    double ox = fmax(qx, 0.0), oy = fmax(qy, 0.0);
    return sqrt(ox * ox + oy * oy) + fmin(fmax(qx, qy), 0.0);
  }
  const double vx[3] = {-0.26 * hr, 0.56 * hr, -0.26 * hr};
  const double vy[3] = {-0.46 * hr, 0.0, 0.46 * hr};
  double dmax = -1e9;
  for (int i = 0; i < 3; i++) {
    double ax = vx[i], ay = vy[i], bx2 = vx[(i + 1) % 3], by2 = vy[(i + 1) % 3];
    double ex = bx2 - ax, ey = by2 - ay;
    double len = sqrt(ex * ex + ey * ey);
    if (len <= 0.0) continue;
    double nx = ey / len, ny = -ex / len;
    if (nx * (0.0 - ax) + ny * (0.0 - ay) > 0.0) {
      nx = -nx;
      ny = -ny;
    }
    double d = (dx - ax) * nx + (dy - ay) * ny;
    if (d > dmax) dmax = d;
  }
  return dmax;
}

static void draw_play_fluid(uint8_t *buf, int stride, const BpUiLayout *L, int playing,
                            int hover) {
  double R = (double)L->btn_r;
  if (R <= 0.0) return;
  double bcx = (double)L->btn_cx, bcy = (double)L->btn_cy;
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  int W = L->width, H = L->height;
  fluid_init();
  int is_hover = hover == BP_UI_HIT_PLAY;
  g_fluid.hover = is_hover;
  fluid_advance_wall();

  BpFluidBlob blobs[BP_FLUID_MAX_BLOBS];
  int nb = fluid_collect_body(blobs, BP_FLUID_MAX_BLOBS);
  if (nb <= 0) return;
  double ccx = bcx + g_fluid.bx * R, ccy = bcy + g_fluid.by * R;
  double t = g_fluid.time;

  // Soft ink shadow underneath the main liquid.
  fill_drop(buf, stride, ccx + 1.2 * u, ccy + 1.8 * u, R * 0.86, BP_INK_R, BP_INK_G, BP_INK_B,
            105);

  // Tiny floating ember/star dust around the blob (behind it), like the site's particle field.
  int x0 = (int)floor(bcx - BP_FLUID_STAGE * R);
  int x1 = (int)ceil(bcx + BP_FLUID_STAGE * R) + 1;
  int y0 = (int)floor(bcy - BP_FLUID_STAGE * R);
  int y1 = (int)ceil(bcy + BP_FLUID_STAGE * R) + 1;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > W) x1 = W;
  if (y1 > H) y1 = H;
  for (int i = 0; i < 30; i++) {
    double h1 = fluid_hash(i, 7, 0x2bu), h2 = fluid_hash(i, 23, 0x71u),
           h3 = fluid_hash(i, 41, 0x9du);
    double ang = h1 * 6.283185307179586 + t * (0.05 + 0.12 * h2) * (i % 2 == 0 ? 1.0 : -1.0);
    double rad = 1.18 + h2 * 2.1;
    double fx = cos(ang) * rad, fy = sin(ang) * rad * 0.86;
    if (fabs(fx) >= BP_FLUID_STAGE || fabs(fy) >= BP_FLUID_STAGE) continue;
    int px = (int)lround(bcx + fx * R), py = (int)lround(bcy + fy * R);
    if (px < x0 || px >= x1 || py < y0 || py >= y1) continue;
    double tw = 0.55 + 0.45 * sin(t * (0.8 + h1 * 1.6) + (double)i * 2.1);
    uint32_t aa = (uint32_t)lround(50.0 + 150.0 * tw * (0.45 + 0.55 * h3));
    if (aa < 25) continue;
    if (h3 > 0.62)
      fill_rect(buf, stride, px, py, 1, 1, BP_PAPER_R, BP_PAPER_G, BP_PAPER_B, (uint8_t)aa);
    else
      fill_rect(buf, stride, px, py, 1, 1, 244, 54, 74, (uint8_t)aa);
  }

  // Metaball field on a fixed 96x96 grid over the stage, bilinearly sampled per pixel.
  double step = (2.0 * BP_FLUID_STAGE) / (double)BP_FLUID_GRID;
  for (int gy = 0; gy < BP_FLUID_GRID; gy++) {
    double fy = -BP_FLUID_STAGE + ((double)gy + 0.5) * step;
    for (int gx = 0; gx < BP_FLUID_GRID; gx++) {
      double fx = -BP_FLUID_STAGE + ((double)gx + 0.5) * step;
      double f = 0.0;
      for (int b = 0; b < nb; b++) {
        double dx = fx - blobs[b].x, dy = fy - blobs[b].y;
        f += (blobs[b].r * blobs[b].r) / (dx * dx + dy * dy + 0.0009);
      }
      g_fluid_grid[gy * BP_FLUID_GRID + gx] = f;
    }
  }
  for (int py = y0; py < y1; py++) {
    double fy = ((double)py + 0.5 - bcy) / R;
    double gyf = (fy + BP_FLUID_STAGE) / step - 0.5;
    for (int px = x0; px < x1; px++) {
      double fx = ((double)px + 0.5 - bcx) / R;
      if (fx < -BP_FLUID_STAGE || fx > BP_FLUID_STAGE) continue;
      double gxf = (fx + BP_FLUID_STAGE) / step - 0.5;
      double field = fluid_grid_sample(gxf, gyf);
      double tt = clampd((field - 0.87) / 0.26, 0.0, 1.0);
      double alpha = tt * tt * (3.0 - 2.0 * tt);
      if (alpha <= 0.01) continue;
      // Surface normal from the metaball field gradient (pseudo-3D raised liquid).
      double gxn = (fluid_grid_sample(gxf + 0.75, gyf) - fluid_grid_sample(gxf - 0.75, gyf)) /
                   (1.5 * step);
      double gyn = (fluid_grid_sample(gxf, gyf + 0.75) - fluid_grid_sample(gxf, gyf - 0.75)) /
                   (1.5 * step);
      double nx = -gxn * 0.50, ny = -gyn * 0.50;
      double nl = sqrt(nx * nx + ny * ny + 1.0);
      nx /= nl;
      ny /= nl;
      double nz = 1.0 / nl;
      double grain = fluid_hash(px, py, 0x51u);
      uint8_t r, g, b;
      fluid_shade(nx, ny, nz, grain, &r, &g, &b);
      // Play/pause glyph is punched out of the liquid (shows the bar/video behind) with a
      // dark wet bevel around the cut lip.
      double hcov = 0.0, hsd = 10.0;
      if (R >= 6.0) {
        hsd = fluid_icon_sd((double)px + 0.5 - ccx, (double)py + 0.5 - ccy, R * 0.90, playing);
        hcov = clampd(0.5 - hsd, 0.0, 1.0);
        if (hsd < 2.0) {
          double lip = clampd(1.0 - fabs(hsd) / 2.0, 0.0, 1.0);
          double lk = lip * lip * 0.62;
          r = (uint8_t)lround((double)r + (44.0 - (double)r) * lk);
          g = (uint8_t)lround((double)g + (4.0 - (double)g) * lk);
          b = (uint8_t)lround((double)b + (11.0 - (double)b) * lk);
        }
        alpha *= 1.0 - hcov * 0.985;
      }
      if (alpha <= 0.004) continue;
      uint32_t aa = (uint32_t)lround(alpha * 252.0);
      if (aa == 0) continue;
      blend_px(buf + (size_t)py * (size_t)stride + (size_t)px * 4, r, g, b, aa);
    }
  }

  // Glossy floating droplets + splash orbs (shaded ruby spheres with paper glints).
  BpFluidBlob spheres[BP_FLUID_SATS + BP_FLUID_DROPS];
  int ns = fluid_collect_spheres(spheres, BP_FLUID_SATS + BP_FLUID_DROPS);
  for (int i = 0; i < ns; i++) {
    double sx = bcx + spheres[i].x * R, sy = bcy + spheres[i].y * R;
    double sr = spheres[i].r * R;
    if (!(sr > 0.3)) continue;
    fluid_draw_sphere(buf, stride, W, H, sx, sy, sr, 100 + i);
  }

}

// Rough ink-stamp button with an Anton label: dark button with red rim normally, red stamp
// with ink text when active (`lit`) or hovered (`hot`).
static void draw_stamp_button(uint8_t *buf, int stride, const BpUiLayout *L, int x, int y,
                              int w, int h, int lit, int hot, const char *label) {
  int ink = L->scale;
  if (ink < 1) ink = 1;
  int lit_now = lit || hot;
  if (lit_now) {
    fill_ink_rect(buf, stride, x, y, w, h, BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 248, ink, 171);
  } else {
    fill_ink_rect(buf, stride, x - ink, y - ink, w + 2 * ink, h + 2 * ink, BP_BLOOD_R,
                  BP_BLOOD_G, BP_BLOOD_B, 215, ink, 171);
    fill_ink_rect(buf, stride, x, y, w, h, BP_INK_R, BP_INK_G, BP_INK_B, 242, ink, 172);
  }
  if (label && *label) {
    if (lit_now)
      draw_text_centered(buf, stride, x + w / 2, y + h / 2, label, L, BP_INK_R, BP_INK_G,
                         BP_INK_B, 250);
    else
      draw_text_centered(buf, stride, x + w / 2, y + h / 2, label, L, BP_PAPER_R, BP_PAPER_G,
                         BP_PAPER_B, 240);
  }
}

static void draw_settings_button(uint8_t *buf, int stride, const BpUiLayout *L, int lit,
                                 int hot) {
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  int ink = L->scale;
  if (ink < 1) ink = 1;
  if (lit || hot) {
    fill_ink_rect(buf, stride, L->settings_x, L->settings_y, L->settings_w, L->settings_h,
                  BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 248, ink, 171);
  } else {
    fill_ink_rect(buf, stride, L->settings_x - ink, L->settings_y - ink,
                  L->settings_w + 2 * ink, L->settings_h + 2 * ink, BP_BLOOD_R, BP_BLOOD_G,
                  BP_BLOOD_B, 215, ink, 171);
    fill_ink_rect(buf, stride, L->settings_x, L->settings_y, L->settings_w, L->settings_h,
                  BP_INK_R, BP_INK_G, BP_INK_B, 242, ink, 172);
  }
  uint8_t lr = (lit || hot) ? BP_INK_R : BP_PAPER_R;
  uint8_t lg = (lit || hot) ? BP_INK_G : BP_PAPER_G;
  uint8_t lb = (lit || hot) ? BP_INK_B : BP_PAPER_B;
  uint8_t kr = (lit || hot) ? BP_INK_R : BP_BLOOD_R;
  uint8_t kg = (lit || hot) ? BP_INK_G : BP_BLOOD_G;
  uint8_t kb = (lit || hot) ? BP_INK_B : BP_BLOOD_B;
  int padx = upx(u, 5);
  int x0 = L->settings_x + padx, x1 = L->settings_x + L->settings_w - padx;
  if (x1 <= x0) x1 = x0 + 1;
  int spacing = upx(u, 4);
  int cy = L->cy;
  int lw = upx(u, 1);
  double kr_rad = (double)upx(u, 2) * 0.55;
  static const double knob_pos[3] = {0.28, 0.72, 0.46};
  for (int j = 0; j < 3; j++) {
    int ly = cy + (j - 1) * spacing;
    fill_rect(buf, stride, x0, ly - lw / 2, x1 - x0, lw < 1 ? 1 : lw, lr, lg, lb, 235);
    double kx = (double)x0 + knob_pos[j] * (double)(x1 - x0 - 1) + 0.5;
    fill_circle(buf, stride, kx, (double)ly + 0.5, kr_rad, kr, kg, kb, 250);
  }
}

static void draw_arc(uint8_t *buf, int stride, double cx, double cy, double radius,
                     double a0, double a1, double thickness, uint8_t r, uint8_t g, uint8_t b,
                     uint8_t a) {
  double rad = thickness * 0.5;
  if (rad < 0.5) rad = 0.5;
  int steps = (int)ceil(fabs(a1 - a0) * (radius + rad));
  if (steps < 8) steps = 8;
  for (int i = 0; i <= steps; i++) {
    double t = (double)i / (double)steps;
    double ang = a0 + (a1 - a0) * t;
    fill_circle(buf, stride, cx + cos(ang) * radius, cy + sin(ang) * radius, rad, r, g, b, a);
  }
}

static void draw_slash(uint8_t *buf, int stride, double x0, double y0, double x1, double y1,
                       double thickness, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  double rad = thickness * 0.5;
  if (rad < 0.5) rad = 0.5;
  double dx = x1 - x0, dy = y1 - y0;
  int steps = (int)ceil(sqrt(dx * dx + dy * dy) * 2.0);
  if (steps < 8) steps = 8;
  for (int i = 0; i <= steps; i++) {
    double t = (double)i / (double)steps;
    fill_circle(buf, stride, x0 + dx * t, y0 + dy * t, rad, r, g, b, a);
  }
}

// Main-bar mute stamp: speaker icon with blood-red sound arcs, or red stamped speaker with
// an ink slash when muted (or volume is 0).
static void draw_mute_button(uint8_t *buf, int stride, const BpUiLayout *L, int muted, int hot,
                             int volume_pct) {
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  int ink = L->scale;
  if (ink < 1) ink = 1;
  int lit = muted || hot;
  if (lit) {
    fill_ink_rect(buf, stride, L->mute_x, L->mute_y, L->mute_w, L->mute_h, BP_BLOOD_R,
                  BP_BLOOD_G, BP_BLOOD_B, 248, ink, 181);
  } else {
    fill_ink_rect(buf, stride, L->mute_x - ink, L->mute_y - ink, L->mute_w + 2 * ink,
                  L->mute_h + 2 * ink, BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 215, ink, 181);
    fill_ink_rect(buf, stride, L->mute_x, L->mute_y, L->mute_w, L->mute_h, BP_INK_R, BP_INK_G,
                  BP_INK_B, 242, ink, 182);
  }
  uint8_t ir = lit ? BP_INK_R : BP_PAPER_R;
  uint8_t ig = lit ? BP_INK_G : BP_PAPER_G;
  uint8_t ib = lit ? BP_INK_B : BP_PAPER_B;
  uint8_t wr = lit ? BP_INK_R : BP_BLOOD_R;
  uint8_t wg = lit ? BP_INK_G : BP_BLOOD_G;
  uint8_t wb = lit ? BP_INK_B : BP_BLOOD_B;
  double W = (double)L->mute_w, H = (double)L->mute_h;
  double cx = (double)L->mute_x + W * 0.5, cy = (double)L->cy;
  double bx0 = cx - 0.36 * W, bx1 = cx - 0.16 * W;
  double body_half = 0.11 * H;
  int body_x = (int)lround(bx0);
  int body_w = (int)lround(bx1 - bx0);
  if (body_w < 1) body_w = 1;
  int body_y = (int)lround(cy - body_half);
  int body_h = (int)lround(2.0 * body_half);
  if (body_h < 1) body_h = 1;
  fill_rect(buf, stride, body_x, body_y, body_w, body_h, ir, ig, ib, 250);
  double cone_x = cx + 0.02 * W;
  double cone_half = 0.33 * H;
  int x_start = (int)lround(bx1), x_end = (int)lround(cone_x);
  int span = x_end - x_start;
  if (span < 1) span = 1;
  for (int i = 0; i < span; i++) {
    double t = (double)(i + 1) / (double)span;
    double half = body_half + (cone_half - body_half) * t;
    int y0 = (int)lround(cy - half), y1 = (int)lround(cy + half);
    if (y1 <= y0) y1 = y0 + 1;
    fill_rect(buf, stride, x_start + i, y0, 1, y1 - y0, ir, ig, ib, 250);
  }
  int silenced = muted || volume_pct <= 0;
  if (silenced) {
    double th = (double)upx(u, 1.5);
    if (th < 1.2) th = 1.2;
    draw_slash(buf, stride, cx - 0.34 * W, cy - 0.34 * H, cx + 0.34 * W, cy + 0.34 * H, th,
               wr, wg, wb, 255);
  } else {
    double acx = cone_x - 0.02 * W;
    double th = (double)upx(u, 1.2);
    if (th < 1.0) th = 1.0;
    draw_arc(buf, stride, acx, cy, 0.22 * W, -0.72, 0.72, th, wr, wg, wb, 255);
    if (volume_pct >= 60)
      draw_arc(buf, stride, acx, cy, 0.38 * W, -0.68, 0.68, th, wr, wg, wb, 255);
  }
}

static void draw_settings_panel(uint8_t *buf, int stride, const BpUiLayout *L,
                                const BpUiSettingsView *sv) {
  if (!sv || !sv->open) return;
  BpUiSettingsPanel P = bp_ui_settings(L);
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  int ink = L->scale;
  if (ink < 1) ink = 1;
  // Rough red stamp rim + ink panel.
  fill_ink_rect(buf, stride, P.x - ink, P.y - ink, P.w + 2 * ink, P.h + 2 * ink, BP_BLOOD_R,
                BP_BLOOD_G, BP_BLOOD_B, 242, ink, 131);
  fill_ink_rect(buf, stride, P.x, P.y, P.w, P.h, BP_INK_R, BP_INK_G, BP_INK_B, 247, ink, 132);

  // Header: SETTINGS in Anton paper glyphs, red ink rule underneath.
  draw_text(buf, stride, P.x + P.pad, P.header_y, "SETTINGS", L, BP_PAPER_R, BP_PAPER_G,
            BP_PAPER_B, 250);
  int sep_y = P.header_y + L->text_h + upx(u, 5);
  for (int x = P.x + P.pad; x < P.x + P.w - P.pad; x++) {
    int dy = ink_dy(x, 141, ink);
    fill_rect(buf, stride, x, sep_y + dy, 1, ink, BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 210);
  }

  static const char *labels[BP_UI_SETTINGS_ROWS] = {
      "UI SIZE", "VOLUME", "AUTO-HIDE", "SCALER", "ZOOM",
      "SUB SIZE", "SUB POS", "AUDIO LANG", "SUB LANG"};
  char values[BP_UI_SETTINGS_ROWS][16];
  snprintf(values[0], sizeof(values[0]), "%d%%", sv->ui_scale_pct);
  snprintf(values[1], sizeof(values[1]), "%d%%", sv->volume_pct);
  format_hide_value((uint64_t)(sv->auto_hide_ms > 0 ? sv->auto_hide_ms : 0), values[2],
                    sizeof(values[2]));
  snprintf(values[3], sizeof(values[3]), "%s", sv->scaler ? "CUBIC" : "BILINEAR");
  snprintf(values[4], sizeof(values[4]), "%s", zoom_label(sv->zoom));
  snprintf(values[5], sizeof(values[5]), "%d%%", sv->sub_scale_pct);
  snprintf(values[6], sizeof(values[6]), "%d", sv->sub_pos);
  format_lang_value(sv->audio_lang, values[7], sizeof(values[7]));
  format_lang_value(sv->sub_lang, values[8], sizeof(values[8]));

  int inner_x0 = P.x + P.pad;
  int inner_x1 = P.x + P.w - P.pad;
  for (int i = 0; i < BP_UI_SETTINGS_ROWS; i++) {
    int ry = P.row_y[i];
    int ty = ry + (P.row_h - L->text_h) / 2;
    if (i > 0) fill_rect(buf, stride, inner_x0, ry, inner_x1 - inner_x0, 1, BP_PAPER_R,
                         BP_PAPER_G, BP_PAPER_B, 24);
    draw_text(buf, stride, inner_x0, ty, labels[i], L, BP_PAPER_R, BP_PAPER_G, BP_PAPER_B, 240);
    int vw = text_width(values[i], L);
    int vx = P.minus_x - P.btn_gap - vw;
    draw_text(buf, stride, vx, ty, values[i], L, BP_PAPER_R, BP_PAPER_G, BP_PAPER_B, 232);
    int by = ry + (P.row_h - P.btn_size) / 2;
    int plus_x = P.minus_x + P.btn_size + P.btn_gap;
    int minus_hit = BP_UI_SETTINGS_HIT_UI_MINUS + 2 * i;
    int plus_hit = BP_UI_SETTINGS_HIT_UI_PLUS + 2 * i;
    draw_stamp_button(buf, stride, L, P.minus_x, by, P.btn_size, P.btn_size, 0,
                      sv->hover_action == minus_hit, "-");
    draw_stamp_button(buf, stride, L, plus_x, by, P.btn_size, P.btn_size, 0,
                      sv->hover_action == plus_hit, "+");
  }

  // Footer: saved indicator and CLOSE stamp.
  int fsep = P.footer_y - upx(u, 3);
  fill_rect(buf, stride, inner_x0, fsep, inner_x1 - inner_x0, 1, BP_PAPER_R, BP_PAPER_G,
            BP_PAPER_B, 24);
  int fy = P.footer_y + (P.footer_h - L->text_h) / 2;
  if (sv->saved) {
    double br = 2.4 * u;
    draw_drop_bullet(buf, stride, (double)inner_x0 + br, (double)fy + (double)L->text_h * 0.5,
                     br, 0);
    int sx = inner_x0 + (int)lround(br * 2.2) + upx(u, 3);
    draw_text(buf, stride, sx, fy, "SAVED", L, BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 250);
  }
  draw_stamp_button(buf, stride, L, P.close_x, P.close_y, P.close_w, P.close_h, 0,
                    sv->hover_action == BP_UI_SETTINGS_HIT_CLOSE, "CLOSE");
}

// --- glossy blood timeline -------------------------------------------------------------
//
// The playback timeline is a horizontal liquid stream: a dark wine glass groove, a glossy
// ruby liquid column with undulating top/bottom edges, cylindrical metallic shading (same
// ruby/wine/paper palette as the play fluid), grain sparkles and a meniscus bulge leading into
// a small glossy blood-drop handle. A 1D lookup table shades the tube cross-section cheaply.

#define BP_TUBE_LUT 129
static double g_tube_r[BP_TUBE_LUT], g_tube_g[BP_TUBE_LUT], g_tube_b[BP_TUBE_LUT];
static int g_tube_ready = 0;

static void tube_lut_init(void) {
  if (g_tube_ready) return;
  for (int i = 0; i < BP_TUBE_LUT; i++) {
    double ny = -1.0 + 2.0 * (double)i / (double)(BP_TUBE_LUT - 1);
    double nz = sqrt(fmax(0.0, 1.0 - ny * ny));
    uint8_t r, g, b;
    fluid_shade(0.0, ny, nz, 0.5, &r, &g, &b);
    g_tube_r[i] = (double)r;
    g_tube_g[i] = (double)g;
    g_tube_b[i] = (double)b;
  }
  g_tube_ready = 1;
}

typedef struct {
  double x, y, r;
} BpDropBlob;

static double drop_field(double fx, double fy, const BpDropBlob *blobs, int n) {
  double f = 0.0;
  for (int i = 0; i < n; i++) {
    double dx = fx - blobs[i].x, dy = fy - blobs[i].y;
    f += (blobs[i].r * blobs[i].r) / (dx * dx + dy * dy + 0.06);
  }
  return f;
}

// Small glossy blood-drop handle (main bead + taper + tip) merged together via metaballs and
// shaded with the same field-gradient normals / ruby-paper lighting as the play fluid.
static void draw_blood_drop(uint8_t *buf, int stride, int W, int H, double cx, double cy,
                            double hr, double lean, double t) {
  if (hr < 2.0) return;
  fill_circle(buf, stride, cx + hr * 0.14, cy + hr * 0.26, hr * 0.84, BP_INK_R, BP_INK_G,
              BP_INK_B, 95);
  // Blob centres are relative to the drop centre (same space as fx/fy in the loops below).
  BpDropBlob blobs[3];
  blobs[0] = (BpDropBlob){0.0, 0.0, hr * 0.80};
  blobs[1] = (BpDropBlob){lean * hr * 0.85, -hr * 0.70, hr * 0.46};
  blobs[2] = (BpDropBlob){lean * hr * 1.45, -hr * 1.22 + sin(t * 3.2) * hr * 0.04, hr * 0.24};
  int x0 = (int)floor(cx - 1.40 * hr), x1 = (int)ceil(cx + 1.40 * hr);
  int y0 = (int)floor(cy - 1.72 * hr), y1 = (int)ceil(cy + 1.02 * hr);
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= W) x1 = W - 1;
  if (y1 >= H) y1 = H - 1;
  double gscale = 0.42 * hr;
  const double ge = 0.55;
  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      double fx = (double)px + 0.5 - cx, fy = (double)py + 0.5 - cy;
      double f = drop_field(fx, fy, blobs, 3);
      if (f <= 0.76) continue;
      double gx = (drop_field(fx + ge, fy, blobs, 3) - drop_field(fx - ge, fy, blobs, 3)) /
                  (2.0 * ge);
      double gy = (drop_field(fx, fy + ge, blobs, 3) - drop_field(fx, fy - ge, blobs, 3)) /
                  (2.0 * ge);
      double nx = -gx * gscale, ny = -gy * gscale;
      double nl = sqrt(nx * nx + ny * ny + 1.0);
      nx /= nl;
      ny /= nl;
      double nz = 1.0 / nl;
      double tt = clampd((f - 0.86) / 0.28, 0.0, 1.0);
      double alpha = tt * tt * (3.0 - 2.0 * tt);
      if (alpha <= 0.01) continue;
      double grain = fluid_hash(px, py, 0x3du);
      uint8_t r, g, b;
      fluid_shade(nx, ny, nz, grain, &r, &g, &b);
      uint32_t aa = (uint32_t)lround(alpha * 252.0);
      if (aa == 0) continue;
      blend_px(buf + (size_t)py * (size_t)stride + (size_t)px * 4, r, g, b, aa);
    }
  }
  // Wet paper glint on the bead so tiny handles still read as glossy liquid.
  int gxp = (int)lround(cx - hr * 0.26), gyp = (int)lround(cy - hr * 0.34);
  if (gxp >= 0 && gxp < W && gyp >= 0 && gyp < H)
    fill_rect(buf, stride, gxp, gyp, hr > 9.0 ? 2 : 1, 1, 250, 236, 232, 205);
  if (hr > 8.0 && gxp + 1 >= 0 && gxp + 1 < W && gyp + 1 >= 0 && gyp + 1 < H)
    fill_rect(buf, stride, gxp + 1, gyp + 1, 1, 1, 250, 214, 212, 150);
}

// Glossy ruby liquid column from x0 to the front x1, centred on cy. Shared by the playback
// timeline and the (hover-revealed) volume slider so both read as the same liquid blood.
static void draw_blood_stream(uint8_t *buf, int stride, int W, int H, double x0, double x1,
                              double cy, double half_base, double u, double t, int hot,
                              double phase, double dim) {
  if (!(x1 > x0 + 0.5)) return;
  tube_lut_init();
  int xlo = (int)floor(x0);
  if (xlo < 0) xlo = 0;
  int xhi = (int)ceil(x1);
  if (xhi >= W) xhi = W - 1;
  int ylo = (int)floor(cy - half_base - 2.5), yhi = (int)ceil(cy + half_base + 2.5);
  if (ylo < 0) ylo = 0;
  if (yhi >= H) yhi = H - 1;
  for (int px = xlo; px <= xhi; px++) {
    double xnom = (double)px + 0.5;
    if (xnom > x1 + 0.5) break;
    double xx = xnom + phase * 37.0;
    double wave = (sin(xx * 0.047 + t * 2.2) + 0.55 * sin(xx * 0.109 - t * 1.4) +
                   0.35 * sin(xx * 0.231 + t * 3.1)) * 0.44 * u;
    double half_h = half_base + wave * 0.90;
    double bulge_d = x1 - xnom;
    double sig = 1.6 * u + 1.2;
    half_h *= 1.0 + 0.20 * exp(-(bulge_d * bulge_d) / (2.0 * sig * sig));
    // Round cap at the start of the stream.
    if (xnom < x0 + half_base) {
      double cdx = x0 + half_base - xnom;
      if (cdx >= half_base) continue;
      double caph = sqrt(fmax(0.0, half_base * half_base - cdx * cdx));
      if (caph < half_h) half_h = caph;
    }
    if (half_h <= 0.06) continue;
    for (int py = ylo; py <= yhi; py++) {
      double dy = (double)py + 0.5 - cy;
      double ny = dy / half_h;
      if (ny <= -1.08 || ny >= 1.08) continue;
      double cov = clampd((1.0 - fabs(ny)) * half_h + 0.5, 0.0, 1.0);
      if (cov <= 0.01) continue;
      double fi = clampd((ny + 1.0) * 0.5, 0.0, 1.0) * (double)(BP_TUBE_LUT - 1);
      int i0 = (int)fi;
      if (i0 > BP_TUBE_LUT - 2) i0 = BP_TUBE_LUT - 2;
      double ft = fi - (double)i0;
      double r = g_tube_r[i0] * (1.0 - ft) + g_tube_r[i0 + 1] * ft;
      double g = g_tube_g[i0] * (1.0 - ft) + g_tube_g[i0 + 1] * ft;
      double b = g_tube_b[i0] * (1.0 - ft) + g_tube_b[i0 + 1] * ft;
      double grain = fluid_hash(px, py, 0x71u);
      double dk = 0.93 + 0.13 * grain;
      r *= dk;
      g *= dk;
      b *= dk;
      double spk = clampd((grain - 0.76) / 0.24, 0.0, 1.0);
      spk *= spk;
      double band = 1.0 - 0.78 * clampd(fabs(ny + 0.36) * 2.4, 0.0, 1.0);
      double amt = spk * (hot ? 0.56 : 0.44) * band;
      r += (252.0 - r) * amt;
      g += (176.0 - g) * amt;
      b += (182.0 - b) * amt;
      r *= dim;
      g *= dim;
      b *= dim;
      uint32_t aa = (uint32_t)lround(cov * 252.0);
      if (aa == 0) continue;
      blend_px(buf + (size_t)py * (size_t)stride + (size_t)px * 4,
               (uint8_t)lround(clampd(r, 0.0, 255.0)), (uint8_t)lround(clampd(g, 0.0, 255.0)),
               (uint8_t)lround(clampd(b, 0.0, 255.0)), aa);
    }
  }
}

static void draw_blood_timeline(uint8_t *buf, int stride, const BpUiLayout *L, double shown,
                                int hot, double t) {
  int W = L->width, H = L->height;
  int tx = L->track_x, tw = L->track_w;
  if (tw <= 0) return;
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  double half_base = (double)L->track_h * 0.5 + (double)upx(u, 0.5);
  double cy = (double)L->cy;
  int gx0 = tx, gx1 = tx + tw - 1;
  int gy0 = (int)floor(cy - half_base), gy1 = (int)ceil(cy + half_base);
  int gr = (int)lround(half_base);
  if (gx1 < 0 || gx0 >= W) return;
  // Dark glassy blood groove for the unplayed part.
  fill_round_rect(buf, stride, gx0, gy0, gx1 - gx0 + 1, gy1 - gy0 + 1, gr, 26, 5, 11, 238);
  int inset = gr;
  if (gx1 - gx0 > 2 * inset + 2) {
    int yh = gy0 + upx(u, 1);
    int yb = gy1 - upx(u, 1);
    for (int x = gx0 + inset; x <= gx1 - inset; x++) {
      if (yh >= 0 && yh < H)
        fill_rect(buf, stride, x, yh, 1, 1, 242, 156, 168, hot ? 82 : 46);
      if (yb >= 0 && yb < H) fill_rect(buf, stride, x, yb, 1, 1, 0, 0, 0, 52);
    }
  }

  // Glossy liquid progress stream.
  double hx = (double)tx + shown * (double)tw;
  draw_blood_stream(buf, stride, W, H, (double)tx, hx, cy, half_base, u, t, hot, 0.0, 1.0);

  // Little glossy beads clinging to the played stream (top or bottom edge), revealing
  // themselves as the liquid front passes their fixed position along the timeline.
  if (hx > (double)tx + 8.0) {
    for (int i = 0; i < 10; i++) {
      double h1 = fluid_hash(i, 5, 0x91u), h2 = fluid_hash(i, 17, 0x31u),
             h3 = fluid_hash(i, 29, 0x77u);
      double bx = (double)tx + (0.04 + 0.92 * h1) * (double)tw;
      if (bx < (double)tx + half_base + 3.0 || bx > hx - half_base * 1.6) continue;
      double br = (0.34 + 0.24 * h3) * half_base;
      double side = h2 > 0.5 ? -1.0 : 1.0;
      double by = cy + side * (half_base * 0.74 + br * 0.28);
      double wob = sin(t * (0.55 + 0.4 * h1) + (double)i * 1.7) * 0.16 * half_base;
      fluid_draw_sphere(buf, stride, W, H, bx + wob, by, br, 220 + i);
    }
  }

  // Small glossy blood-drop handle at the stream end.
  double hr = (double)L->handle_r + (double)upx(u, 1);
  if (hot) hr *= 1.06;
  double lean = sin(t * 2.4) * 0.14 + sin(t * 1.1 + 1.0) * 0.06;
  draw_blood_drop(buf, stride, W, H, hx, cy, hr, lean, t);
}

// Vertical variant of the glossy liquid column for the volume flyout: fills from y_bottom up
// to the front y_top; the highlight band runs down the left side (lit from upper-left).
static void draw_blood_stream_v(uint8_t *buf, int stride, int W, int H, double cx,
                                double y_top, double y_bottom, double half_base, double u,
                                double t, int hot, double phase, double dim) {
  if (!(y_bottom > y_top + 0.5)) return;
  tube_lut_init();
  int ylo = (int)floor(y_top);
  if (ylo < 0) ylo = 0;
  int yhi = (int)ceil(y_bottom);
  if (yhi >= H) yhi = H - 1;
  int xlo = (int)floor(cx - half_base - 3.0);
  if (xlo < 0) xlo = 0;
  int xhi = (int)ceil(cx + half_base + 3.0);
  if (xhi >= W) xhi = W - 1;
  for (int py = ylo; py <= yhi; py++) {
    double ynom = (double)py + 0.5;
    if (ynom > y_bottom + 0.5) break;
    double yy = ynom + phase * 37.0;
    double wave = (sin(yy * 0.047 + t * 2.2) + 0.55 * sin(yy * 0.109 - t * 1.4) +
                   0.35 * sin(yy * 0.231 + t * 3.1)) * 0.30 * u;
    double half_w = half_base + wave * 0.65;
    double bulge_d = ynom - y_top;
    double sig = 1.6 * u + 1.2;
    half_w *= 1.0 + 0.18 * exp(-(bulge_d * bulge_d) / (2.0 * sig * sig));
    if (ynom > y_bottom - half_base) {
      double cdy = ynom - (y_bottom - half_base);
      if (cdy >= half_base) continue;
      double capw = sqrt(fmax(0.0, half_base * half_base - cdy * cdy));
      if (capw < half_w) half_w = capw;
    }
    if (half_w <= 0.06) continue;
    for (int px = xlo; px <= xhi; px++) {
      double dx = (double)px + 0.5 - cx;
      double nx = dx / half_w;
      if (nx <= -1.08 || nx >= 1.08) continue;
      double cov = clampd((1.0 - fabs(nx)) * half_w + 0.5, 0.0, 1.0);
      if (cov <= 0.01) continue;
      double fi = clampd((nx + 1.0) * 0.5, 0.0, 1.0) * (double)(BP_TUBE_LUT - 1);
      int i0 = (int)fi;
      if (i0 > BP_TUBE_LUT - 2) i0 = BP_TUBE_LUT - 2;
      double ft = fi - (double)i0;
      double r = g_tube_r[i0] * (1.0 - ft) + g_tube_r[i0 + 1] * ft;
      double g = g_tube_g[i0] * (1.0 - ft) + g_tube_g[i0 + 1] * ft;
      double b = g_tube_b[i0] * (1.0 - ft) + g_tube_b[i0 + 1] * ft;
      double grain = fluid_hash(px, py, 0x71u);
      double dk = 0.93 + 0.13 * grain;
      r *= dk;
      g *= dk;
      b *= dk;
      double spk = clampd((grain - 0.76) / 0.24, 0.0, 1.0);
      spk *= spk;
      double band = 1.0 - 0.78 * clampd(fabs(nx + 0.36) * 2.4, 0.0, 1.0);
      double amt = spk * (hot ? 0.56 : 0.44) * band;
      r += (252.0 - r) * amt;
      g += (176.0 - g) * amt;
      b += (182.0 - b) * amt;
      r *= dim;
      g *= dim;
      b *= dim;
      uint32_t aa = (uint32_t)lround(cov * 252.0);
      if (aa == 0) continue;
      blend_px(buf + (size_t)py * (size_t)stride + (size_t)px * 4,
               (uint8_t)lround(clampd(r, 0.0, 255.0)), (uint8_t)lround(clampd(g, 0.0, 255.0)),
               (uint8_t)lround(clampd(b, 0.0, 255.0)), aa);
    }
  }
}

// Hover-revealed volume flyout: a small ink-stamp panel pops up vertically above the mute
// speaker icon, containing a vertical glossy blood tube (not a horizontal bar) with a
// glossy drop handle at the current level.
static void draw_blood_volume(uint8_t *buf, int stride, const BpUiLayout *L, int volume_pct,
                              int muted, int hot, double t) {
  int W = L->width, H = L->height;
  int px0 = L->vol_x, py0 = L->vol_y, pw = L->vol_w, ph = L->vol_h;
  if (pw <= 0 || ph <= 0) return;
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  int ink = L->scale;
  if (ink < 1) ink = 1;
  if (px0 < 0) px0 = 0;
  if (py0 < 0) py0 = 0;
  if (px0 + pw > W) pw = W - px0;
  if (py0 + ph > H) ph = H - py0;
  if (pw <= 0 || ph <= 0) return;
  // Rough red stamp rim + ink panel.
  fill_ink_rect(buf, stride, px0 - ink, py0 - ink, pw + 2 * ink, ph + 2 * ink, BP_BLOOD_R,
                BP_BLOOD_G, BP_BLOOD_B, 238, ink, 301);
  fill_ink_rect(buf, stride, px0, py0, pw, ph, BP_INK_R, BP_INK_G, BP_INK_B, 246, ink, 302);
  int pad = vol_pad_px(L), head = vol_head_px(L);
  double cx = (double)px0 + (double)pw * 0.5;
  double half_w = ((double)pw - 2.0 * (double)pad) * 0.5;
  if (half_w < 1.5) half_w = 1.5;
  double y_top = (double)(py0 + pad + head);
  double y_bot = (double)(py0 + ph - pad);
  if (y_bot - y_top < 4.0) return;
  // Dark glass tube groove + subtle left glass highlight.
  fill_round_rect(buf, stride, (int)lround(cx - half_w), (int)lround(y_top),
                  (int)lround(2.0 * half_w), (int)lround(y_bot - y_top), (int)lround(half_w),
                  24, 5, 10, 235);
  int hx = (int)lround(cx - half_w) + 1;
  if (hx >= 0 && hx < W) {
    for (int y = (int)y_top + upx(u, 2); y < (int)y_bot - upx(u, 2); y++)
      fill_rect(buf, stride, hx, y, 1, 1, 242, 156, 168, hot ? 64 : 36);
  }
  if (volume_pct < 0) volume_pct = 0;
  if (volume_pct > 200) volume_pct = 200;
  double frac = (double)volume_pct / 200.0;
  // 100% unity mark: a tiny paper notch across the tube at half height (above it = boost).
  int unit_y = (int)lround((y_top + y_bot) * 0.5);
  for (int x = (int)lround(cx - half_w) - upx(u, 1);
       x <= (int)lround(cx + half_w) + upx(u, 1); x++) {
    if (x >= 0 && x < W && unit_y >= 0 && unit_y < H)
      fill_rect(buf, stride, x, unit_y, 1, 1, BP_PAPER_R, BP_PAPER_G, BP_PAPER_B, 150);
  }
  double front = y_bot - frac * (y_bot - y_top);
  draw_blood_stream_v(buf, stride, W, H, cx, front, y_bot, half_w, u, t, hot, 2.3,
                      muted ? 0.62 : 1.0);
  double hr = ((double)L->handle_r + (double)upx(u, 1)) * 0.80;
  if (hot) hr *= 1.06;
  double lean = sin(t * 2.4 + 0.8) * 0.14 + sin(t * 1.1 + 1.7) * 0.06;
  draw_blood_drop(buf, stride, W, H, cx, front, hr, lean, t);
}

// --- subtitles + compact context menu ---------------------------------------------------

// Convert UTF-8 subtitle text into Anton-renderable uppercase ASCII, stripping ASS/HTML
// leftovers and collapsing whitespace while preserving line breaks.
static void subtitle_ascii(const char *src, char *dst, size_t cap) {
  if (!dst || cap == 0) return;
  dst[0] = '\0';
  if (!src) return;
  size_t o = 0;
  int prev_space = 0;
  const unsigned char *p = (const unsigned char *)src;
  while (*p && o + 2 < cap) {
    unsigned char c = *p;
    if (c == '\n' || c == '\r') {
      if (c == '\r' && p[1] == '\n') p++;
      while (o > 0 && dst[o - 1] == ' ') o--;
      if (o > 0 && dst[o - 1] != '\n') dst[o++] = '\n';
      prev_space = 0;
      p++;
      continue;
    }
    if (c == '\t') c = ' ';
    if (c == '<' || c == '{') {
      unsigned char close = c == '<' ? '>' : '}';
      const unsigned char *q = p + 1;
      while (*q && *q != close) q++;
      if (*q == close) {
        p = q + 1;
        continue;
      }
    }
    if (c >= 0x80) {
      int len = 1;
      if ((c & 0xE0) == 0xC0) len = 2;
      else if ((c & 0xF0) == 0xE0) len = 3;
      else if ((c & 0xF8) == 0xF0) len = 4;
      for (int i = 0; i < len && p[i]; i++) p++;
      if (!prev_space && o > 0 && dst[o - 1] != '\n') {
        dst[o++] = ' ';
        prev_space = 1;
      }
      continue;
    }
    char u = (char)toupper((int)c);
    if (u == ' ') {
      if (!prev_space && o > 0 && dst[o - 1] != '\n') {
        dst[o++] = ' ';
        prev_space = 1;
      }
      p++;
      continue;
    }
    if (glyph_for(u)) {
      dst[o++] = u;
      prev_space = 0;
    }
    p++;
  }
  while (o > 0 && (dst[o - 1] == ' ' || dst[o - 1] == '\n')) o--;
  dst[o] = '\0';
}

static int subtitle_wrap(const char *clean, int glyph_h, double max_w, char lines[4][192]) {
  int n = 0;
  const char *p = clean;
  while (*p && n < 4) {
    const char *e = p;
    while (*e && *e != '\n') e++;
    char cur[192];
    cur[0] = '\0';
    size_t clen = 0;
    const char *q = p;
    while (q < e) {
      const char *ws = q;
      while (q < e && *q != ' ') q++;
      const char *we = q;
      while (q < e && *q == ' ') q++;
      size_t wl = (size_t)(we - ws);
      if (wl >= sizeof(cur) - clen - 2) break;
      char trial[192];
      memcpy(trial, cur, clen);
      memcpy(trial + clen, ws, wl);
      size_t tl = clen + wl;
      if (q < e) trial[tl++] = ' ';
      trial[tl] = '\0';
      if (clen > 0 && text_width_px(trial, glyph_h) > max_w) {
        memcpy(lines[n], cur, clen);
        lines[n][clen] = '\0';
        n++;
        cur[0] = '\0';
        clen = 0;
        if (n >= 4) break;
      }
      memcpy(cur + clen, ws, wl);
      clen += wl;
      if (q < e) cur[clen++] = ' ';
      cur[clen] = '\0';
    }
    if (clen > 0 && n < 4) {
      memcpy(lines[n], cur, clen + 1);
      n++;
    }
    p = (*e == '\n') ? e + 1 : e;
  }
  return n;
}

typedef struct {
  int lines;
  int glyph_h;
  int line_h;
  int pad_x, pad_y;
  int band_h;
  char text[4][192];
} BpSubtitleLayout;

static BpSubtitleLayout subtitle_layout(const BpUiLayout *L) {
  BpSubtitleLayout S;
  memset(&S, 0, sizeof(S));
  if (!L || !g_subtitle[0] || L->width <= 0) return S;
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  char clean[1024];
  subtitle_ascii(g_subtitle, clean, sizeof(clean));
  if (!clean[0]) return S;
  S.glyph_h = upx(u, 13.0 * g_sub_scale);
  if (S.glyph_h < 8) S.glyph_h = 8;
  S.line_h = S.glyph_h + upx(u, 4);
  S.pad_x = upx(u, 10);
  S.pad_y = upx(u, 6);
  double max_w = (double)L->width * 0.82 - 2.0 * (double)S.pad_x;
  if (max_w < 40.0) max_w = 40.0;
  S.lines = subtitle_wrap(clean, S.glyph_h, max_w, S.text);
  if (S.lines <= 0) return S;
  S.band_h = S.lines * S.line_h + 2 * S.pad_y;
  return S;
}

static int subtitle_top_y(const BpUiLayout *L, const BpSubtitleLayout *S) {
  return subtitle_bottom_y(L) - S->band_h;
}

static int subtitle_bitmap_rect(const BpUiLayout *L, int *x, int *y, int *dw, int *dh) {
  if (!L || !bp_ui_subtitle_bitmap_active()) return 0;
  double max_w = (double)L->width * 0.84 * g_sub_scale;
  if (max_w > (double)L->width - 4.0) max_w = (double)L->width - 4.0;
  double max_h = (double)L->height * 0.45 * g_sub_scale;
  double sx = max_w / (double)g_sub_bmp_w, sy = max_h / (double)g_sub_bmp_h;
  double sc = sx < sy ? sx : sy;
  if (sc > 2.5) sc = 2.5;
  int w = (int)lround((double)g_sub_bmp_w * sc);
  int h = (int)lround((double)g_sub_bmp_h * sc);
  if (w < 1) w = 1;
  if (h < 1) h = 1;
  int bottom = subtitle_bottom_y(L);
  int top = bottom - h;
  if (top < 2) top = 2;
  int left = (L->width - w) / 2;
  if (left < 0) left = 0;
  *x = left;
  *y = top;
  *dw = w;
  *dh = h;
  return 1;
}

static void draw_subtitles(uint8_t *buf, int stride, const BpUiLayout *L) {
  if (!buf || !L) return;
  if (bp_ui_subtitle_bitmap_active()) {
    int bx, by, dw, dh;
    if (!subtitle_bitmap_rect(L, &bx, &by, &dw, &dh)) return;
    for (int dy = 0; dy < dh; dy++) {
      int syi = (int)(((long long)dy * g_sub_bmp_h) / dh);
      const uint8_t *srow = g_sub_bmp + (size_t)syi * (size_t)g_sub_bmp_w * 4u;
      int py = by + dy;
      if (py < 0 || py >= L->height) continue;
      for (int dx = 0; dx < dw; dx++) {
        int sxi = (int)(((long long)dx * g_sub_bmp_w) / dw);
        const uint8_t *sp = srow + (size_t)sxi * 4u;
        uint32_t a = sp[3];
        if (a == 0) continue;
        int px = bx + dx;
        if (px < 0 || px >= L->width) continue;
        blend_px(buf + (size_t)py * (size_t)stride + (size_t)px * 4, sp[0], sp[1], sp[2], a);
      }
    }
    return;
  }
  if (!g_subtitle[0]) return;
  BpSubtitleLayout S = subtitle_layout(L);
  if (S.lines <= 0) return;
  int top = subtitle_top_y(L, &S);
  if (top < 0) top = 0;
  int max_tw = 0;
  for (int i = 0; i < S.lines; i++) {
    int tw = (int)ceil(text_width_px(S.text[i], S.glyph_h) - 1e-9);
    if (tw > max_tw) max_tw = tw;
  }
  int W = max_tw + 2 * S.pad_x;
  int x = (L->width - W) / 2;
  if (x < 0) x = 0;
  int ink = L->scale > 0 ? L->scale : 1;
  fill_ink_rect(buf, stride, x, top, W, S.band_h, BP_INK_R, BP_INK_G, BP_INK_B, 188, ink, 411);
  for (int col = 0; col < W; col++) {
    int px = x + col;
    int dy = (int)lround(ink_wave(px, 419) * (double)ink);
    fill_rect(buf, stride, px, top + dy, 1, ink, BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 150);
    fill_rect(buf, stride, px, top + S.band_h - ink + dy, 1, ink, BP_BLOOD_R, BP_BLOOD_G,
              BP_BLOOD_B, 120);
  }
  for (int i = 0; i < S.lines; i++) {
    int tw = (int)ceil(text_width_px(S.text[i], S.glyph_h) - 1e-9);
    int tx = (L->width - tw) / 2;
    int ty = top + S.pad_y + i * S.line_h;
    draw_text_sized(buf, stride, tx, ty, S.text[i], S.glyph_h, BP_PAPER_R, BP_PAPER_G,
                    BP_PAPER_B, 250);
  }
}

static void draw_context_menu(uint8_t *buf, int stride, const BpUiLayout *L,
                              const BpUiSettingsView *sv) {
  if (!g_ctx_open) return;
  BpUiContext C = bp_ui_context(L, g_ctx_px, g_ctx_py);
  int ink = L->scale > 0 ? L->scale : 1;
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  int inset_x = upx(u, 3), inset_y = upx(u, 1);
  fill_ink_rect(buf, stride, C.x - ink, C.y - ink, C.w + 2 * ink, C.h + 2 * ink, BP_BLOOD_R,
                BP_BLOOD_G, BP_BLOOD_B, 236, ink, 431);
  fill_ink_rect(buf, stride, C.x, C.y, C.w, C.h, BP_INK_R, BP_INK_G, BP_INK_B, 246, ink, 432);
  double bullet_r = 2.4 * u;
  for (int i = 0; i < C.count; i++) {
    int row_y = C.y + C.pad + i * C.item_h;
    int hov = g_ctx_hover == i;
    if (hov)
      fill_ink_rect(buf, stride, C.x + inset_x, row_y + inset_y, C.w - 2 * inset_x,
                    C.item_h - 2 * inset_y, BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 248, ink,
                    440 + i);
    draw_drop_bullet(buf, stride, C.x + upx(u, 7) + menu_bullet(L) / 2.0,
                     row_y + C.item_h / 2.0 + bullet_r * 0.2, bullet_r, hov);
    int tx = C.x + upx(u, 8) + menu_bullet(L) + menu_gap(L);
    int ty = row_y + (C.item_h - L->text_h) / 2;
    draw_text(buf, stride, tx, ty, BP_UI_CTX_LABELS[i], L,
              hov ? BP_INK_R : BP_PAPER_R, hov ? BP_INK_G : BP_PAPER_G,
              hov ? BP_INK_B : BP_PAPER_B, hov ? 255 : 220);
  }
  (void)sv;
}

static void ui_draw_common(uint8_t *buf, int stride, const BpUiLayout *L, uint64_t pos_ns,
                           uint64_t duration_ns, uint32_t speed_milli, int playing, int hover,
                           int dragging, double drag_frac, int menu_open, int hover_item,
                           const BpUiSettingsView *sv) {
  if (!buf || !L || L->width <= 0 || L->height <= 0) return;
  if (duration_ns == 0 && !(sv && sv->live)) return;
  int w = L->width, ink = L->scale;
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  if (ink < 1) ink = 1;
  int settings_open = sv && sv->open;

  // Ink scrim fading into the frame + ragged blood-red hairline on the bar top.
  int fade_h = upx(u, 14);
  for (int i = 0; i < fade_h; i++) {
    int y = L->bar_y - fade_h + i;
    if (y < 0) continue;
    uint8_t a = (uint8_t)(i * 100 / fade_h);
    fill_rect(buf, stride, 0, y, w, 1, BP_INK_R, BP_INK_G, BP_INK_B, a);
  }
  fill_rect(buf, stride, 0, L->bar_y, w, L->bar_h, BP_INK_R, BP_INK_G, BP_INK_B, 196);
  for (int x = 0; x < w; x++) {
    int dy = (int)lround(ink_wave(x, 5) * 0.5 * u);
    fill_rect(buf, stride, x, L->bar_y + dy, 1, ink, BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 165);
  }

  // Floating blood-fluid play/pause button (metaball drop, splashes, pull/stretch).
  draw_play_fluid(buf, stride, L, playing, hover);

  // Time readout in Anton paper numerals.
  char cur[32], dur[32];
  double shown = clamp01(duration_ns ? (double)pos_ns / (double)duration_ns : 0.0);
  if (dragging) shown = clamp01(drag_frac);
  uint64_t shown_ns = (uint64_t)(shown * (double)duration_ns + 0.5);
  if (shown_ns > duration_ns) shown_ns = duration_ns;
  format_time(cur, sizeof(cur), shown_ns);
  format_time(dur, sizeof(dur), duration_ns);
  draw_text(buf, stride, L->cur_x, L->cur_y, cur, L, BP_PAPER_R, BP_PAPER_G, BP_PAPER_B, 248);
  draw_text(buf, stride, L->dur_x, L->dur_y, dur, L, BP_PAPER_R, BP_PAPER_G, BP_PAPER_B, 175);

  // Timeline: dark glass groove + glossy liquid blood stream + blood-drop handle.
  int hov_track = hover == BP_UI_HIT_TIMELINE || dragging;
  draw_blood_timeline(buf, stride, L, shown, hov_track, g_fluid.time);

  // Main-bar mute speaker stamp; its glossy blood volume slider is revealed only while the
  // speaker is hovered or the slider is being used/dragged.
  int vol_pct = sv ? sv->volume_pct : 100;
  if (vol_pct < 0) vol_pct = 0;
  if (vol_pct > 200) vol_pct = 200;
  int muted = sv ? sv->muted : 0;
  int vol_open = sv ? sv->volume_open : 0;
  if (vol_open)
    draw_blood_volume(buf, stride, L, vol_pct, muted,
                      hover == BP_UI_HIT_MUTE || hover == BP_UI_HIT_VOLUME, g_fluid.time);
  draw_mute_button(buf, stride, L, muted, hover == BP_UI_HIT_MUTE, vol_pct);

  // Speed selector: ink-stamp pill with red drop bullet; red stamp when hovered/open.
  int hov_speed = hover == BP_UI_HIT_SPEED || hover == BP_UI_HIT_SPEED_ITEM;
  int speed_lit = menu_open || hov_speed;
  if (speed_lit) {
    fill_ink_rect(buf, stride, L->speed_x, L->speed_y, L->speed_w, L->speed_h, BP_BLOOD_R,
                  BP_BLOOD_G, BP_BLOOD_B, 248, ink, 71);
  } else {
    fill_ink_rect(buf, stride, L->speed_x - ink, L->speed_y - ink, L->speed_w + 2 * ink,
                  L->speed_h + 2 * ink, BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 225, ink, 71);
    fill_ink_rect(buf, stride, L->speed_x, L->speed_y, L->speed_w, L->speed_h, BP_INK_R, BP_INK_G,
                  BP_INK_B, 238, ink, 72);
  }
  char spd[16];
  bp_ui_speed_label(speed_milli, spd, sizeof(spd));
  double bullet_r = 2.4 * u;
  double b_cx = L->speed_x + speed_pad(L) + menu_bullet(L) / 2.0;
  double b_cy = L->cy + bullet_r * 0.2;
  draw_drop_bullet(buf, stride, b_cx, b_cy, bullet_r, speed_lit);
  int label_x = L->speed_x + speed_pad(L) + menu_bullet(L) + menu_gap(L);
  int label_y = L->cy - L->text_h / 2;
  if (speed_lit)
    draw_text(buf, stride, label_x, label_y, spd, L, BP_INK_R, BP_INK_G, BP_INK_B, 250);
  else
    draw_text(buf, stride, label_x, label_y, spd, L, BP_PAPER_R, BP_PAPER_G, BP_PAPER_B, 245);

  // Settings ink-stamp button (sliders icon) to the right of the speed selector.
  draw_settings_button(buf, stride, L, settings_open, hover == BP_UI_HIT_SETTINGS);

  // Speed list pop-up above the speed selector.
  if (menu_open) {
    BpUiMenu M = bp_ui_menu(L);
    fill_ink_rect(buf, stride, M.x - ink, M.y - ink, M.w + 2 * ink, M.h + 2 * ink, BP_BLOOD_R,
                  BP_BLOOD_G, BP_BLOOD_B, 235, ink, 91);
    fill_ink_rect(buf, stride, M.x, M.y, M.w, M.h, BP_INK_R, BP_INK_G, BP_INK_B, 244, ink, 92);
    int tx = M.x + menu_pad_x(L) + menu_bullet(L) + menu_gap(L);
    int inset_x = upx(u, 3), inset_y = upx(u, 1);
    int ux0 = M.x + upx(u, 4), ux1 = M.x + M.w - upx(u, 4);
    int uy_off = upx(u, 2);
    for (int i = 0; i < M.count; i++) {
      int row_y = M.y + M.pad + i * M.item_h;
      int selected = BP_UI_SPEEDS[i] == speed_milli;
      int hov = hover_item == i;
      if (selected) {
        fill_ink_rect(buf, stride, M.x + inset_x, row_y + inset_y, M.w - 2 * inset_x,
                      M.item_h - 2 * inset_y, BP_BLOOD_R, BP_BLOOD_G, BP_BLOOD_B, 250, ink,
                      100 + i * 13);
      } else if (hov) {
        fill_ink_rect(buf, stride, M.x + inset_x, row_y + inset_y, M.w - 2 * inset_x,
                      M.item_h - 2 * inset_y, BP_PAPER_R, BP_PAPER_G, BP_PAPER_B, 34, ink,
                      100 + i * 13);
        for (int xcol = ux0; xcol < ux1; xcol++)
          fill_rect(buf, stride, xcol, row_y + M.item_h - uy_off + ink_dy(xcol, 23 + i, ink), 1,
                    ink, BP_BLOOD_HOT_R, BP_BLOOD_HOT_G, BP_BLOOD_HOT_B, 235);
      }
      double by = row_y + M.item_h / 2.0 + bullet_r * 0.2;
      draw_drop_bullet(buf, stride, M.x + menu_pad_x(L) + menu_bullet(L) / 2.0, by, bullet_r,
                       selected);
      char lbl[16];
      bp_ui_speed_label(BP_UI_SPEEDS[i], lbl, sizeof(lbl));
      int ly = row_y + (M.item_h - L->text_h) / 2;
      if (selected)
        draw_text(buf, stride, tx, ly, lbl, L, BP_INK_R, BP_INK_G, BP_INK_B, 255);
      else
        draw_text(buf, stride, tx, ly, lbl, L, BP_PAPER_R, BP_PAPER_G, BP_PAPER_B,
                  hov ? 255 : 215);
    }
  }

  // Subtitle plate floats above the controls, over the video.
  draw_subtitles(buf, stride, L);

  // Settings panel floats above the bar, over the video.
  if (settings_open) draw_settings_panel(buf, stride, L, sv);

  // Compact right-click menu at the pointer.
  draw_context_menu(buf, stride, L, sv);
}

void bp_ui_draw(uint8_t *buf, int stride, const BpUiLayout *L, uint64_t pos_ns,
                uint64_t duration_ns, uint32_t speed_milli, int playing, int hover,
                int dragging, double drag_frac, int menu_open, int hover_item,
                const BpUiSettingsView *settings) {
  g_premult = 0;
  ui_draw_common(buf, stride, L, pos_ns, duration_ns, speed_milli, playing, hover, dragging,
                 drag_frac, menu_open, hover_item, settings);
}

static int strip_top(const BpUiLayout *L, int menu_open, int settings_open,
                     int volume_open) {
  if (g_ctx_open) return 0; // context menu can sit anywhere over the video
  double u = L->unit > 0.0 ? L->unit : g_ui_scale;
  int fade_h = upx(u, 14);
  int top = L->bar_y - fade_h;
  if (bp_ui_subtitle_bitmap_active()) {
    int bx, by, dw, dh;
    if (subtitle_bitmap_rect(L, &bx, &by, &dw, &dh)) {
      int sy = by - upx(u, 2);
      if (sy < top) top = sy;
    }
  } else if (g_subtitle[0]) {
    BpSubtitleLayout S = subtitle_layout(L);
    if (S.lines > 0) {
      int sy = subtitle_top_y(L, &S) - upx(u, 2);
      if (sy < top) top = sy;
    }
  }
  if (menu_open) {
    BpUiMenu M = bp_ui_menu(L);
    int my = M.y - upx(u, 2);
    if (my < top) top = my;
  }
  if (settings_open) {
    BpUiSettingsPanel P = bp_ui_settings(L);
    int py = P.y - upx(u, 6);
    if (py < top) top = py;
  }
  if (volume_open) {
    int vy = L->vol_y - L->scale - 1;
    if (vy < top) top = vy;
  }
  return top < 0 ? 0 : top;
}

int bp_ui_overlay_height(int width, int height, int menu_open, int settings_open,
                         int volume_open) {
  if (width <= 0 || height <= 0) return 0;
  BpUiLayout L = bp_ui_layout(width, height, 1, 1000);
  return height - strip_top(&L, menu_open, settings_open, volume_open);
}

void bp_ui_draw_overlay(uint8_t *rgba, int stride, int width, int height, uint64_t pos_ns,
                        uint64_t duration_ns, uint32_t speed_milli, int playing, int hover,
                        int dragging, double drag_frac, int menu_open, int hover_item,
                        const BpUiSettingsView *settings) {
  if (!rgba || width <= 0 || height <= 0) return;
  if (duration_ns == 0 && !(settings && settings->live)) return;
  BpUiLayout L = bp_ui_layout(width, height, duration_ns, speed_milli);
  int settings_open = settings && settings->open;
  int volume_open = settings && settings->volume_open;
  int top = strip_top(&L, menu_open, settings_open, volume_open);
  int sh = height - top;
  memset(rgba, 0, (size_t)stride * (size_t)sh);
  // Translate the layout so the overlay strip's top sits at row 0 of the texture.
  L.height = sh;
  L.bar_y -= top;
  L.cy -= top;
  L.btn_cy -= top;
  L.btn_y -= top;
  L.cur_y -= top;
  L.dur_y -= top;
  L.speed_y -= top;
  L.settings_y -= top;
  L.mute_y -= top;
  L.vol_y -= top;
  L.track_y -= top;
  g_premult = 1;
  ui_draw_common(rgba, stride, &L, pos_ns, duration_ns, speed_milli, playing, hover, dragging,
                 drag_frac, menu_open, hover_item, settings);
  g_premult = 0;
}
