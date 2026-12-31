// Unit test for the software playback-control layout, hit testing, speed cycle and drawing.
#include "bp_ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails = 0;
#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      fprintf(stderr, "ui_test FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      fails++;                                                                   \
    }                                                                            \
  } while (0)

int main(void) {
  BpUiLayout L = bp_ui_layout(1280, 720, 3000000000ull, 1000);
  CHECK(L.width == 1280 && L.height == 720);
  // Controls are 70% of the old size: old s=2 -> unit=1.4, bar 84 -> 59, glyph 12x20 -> 8x14.
  CHECK(fabs(L.unit - 1.4) < 1e-9);
  CHECK(L.scale == 1);
  CHECK(L.glyph_h == 14);
  CHECK(abs(L.cur_w - 27) <= 1);   // Anton "0:00" at 14 px
  CHECK(abs(L.speed_w - 68) <= 2); // Anton "0.25x" + stamp padding
  CHECK(abs(L.bar_h - 59) <= 1);
  CHECK(abs(L.btn_r - 17) <= 1);
  CHECK(L.settings_w == L.speed_h && L.settings_x + L.settings_w <= 1280);
  CHECK(L.bar_y + L.bar_h == 720);
  CHECK(L.track_w > 200);
  CHECK(L.track_x > L.cur_x && L.dur_x > L.track_x + L.track_w);
  BpUiMenu M720 = bp_ui_menu(&L);
  CHECK(abs(M720.item_h - 28) <= 1); // 70% of the old 40 px rows at 720p
  CHECK(abs(M720.h - 208) <= 2);     // 70% of the old 296 px menu

  // Settings panel geometry and button hit testing.
  BpUiSettingsPanel SP = bp_ui_settings(&L);
  CHECK(SP.x >= 0 && SP.x + SP.w <= 1280);
  CHECK(SP.y >= 0 && SP.y + SP.h < L.bar_y);
  CHECK(SP.w > 250 && SP.w < 600);
  CHECK(SP.row_h > L.text_h && SP.btn_size >= 10);
  for (int i = 0; i < BP_UI_SETTINGS_ROWS; i++) {
    int by = SP.row_y[i] + (SP.row_h - SP.btn_size) / 2;
    int plus_x = SP.minus_x + SP.btn_size + SP.btn_gap;
    CHECK(bp_ui_settings_hit(&L, SP.minus_x + SP.btn_size * 0.5, by + SP.btn_size * 0.5) ==
          BP_UI_SETTINGS_HIT_UI_MINUS + 2 * i);
    CHECK(bp_ui_settings_hit(&L, plus_x + SP.btn_size * 0.5, by + SP.btn_size * 0.5) ==
          BP_UI_SETTINGS_HIT_UI_PLUS + 2 * i);
  }
  CHECK(bp_ui_settings_hit(&L, SP.close_x + SP.close_w * 0.5,
                           SP.close_y + SP.close_h * 0.5) == BP_UI_SETTINGS_HIT_CLOSE);
  CHECK(bp_ui_settings_hit(&L, SP.x + 1, SP.y + SP.h * 0.5) == BP_UI_SETTINGS_HIT_PANEL);
  CHECK(bp_ui_settings_hit(&L, SP.x - 5, SP.y - 5) == BP_UI_SETTINGS_HIT_NONE);

  double frac = -1.0;
  // Play/pause button centre.
  int hit = bp_ui_hit(&L, L.btn_x + L.btn_size / 2.0, L.btn_y + L.btn_size / 2.0, &frac);
  CHECK(hit == BP_UI_HIT_PLAY);
  // Speed button centre.
  hit = bp_ui_hit(&L, L.speed_x + L.speed_w / 2.0, L.speed_y + L.speed_h / 2.0, &frac);
  CHECK(hit == BP_UI_HIT_SPEED);
  // Settings button centre.
  hit = bp_ui_hit(&L, L.settings_x + L.settings_w / 2.0,
                  L.settings_y + L.settings_h / 2.0, &frac);
  CHECK(hit == BP_UI_HIT_SETTINGS);
  // Mute stamp sits left of speed; no horizontal space is reserved for the volume slider,
  // which is a vertical flyout overlapping the top of the mute stamp.
  CHECK(L.dur_x + L.dur_w <= L.mute_x && L.mute_x + L.mute_w < L.speed_x);
  CHECK(L.vol_w == L.mute_w && L.vol_w < 60 && L.vol_h > 60);
  CHECK(L.vol_y < L.mute_y && L.vol_y + L.vol_h >= L.mute_y &&
        L.vol_y + L.vol_h < L.mute_y + L.mute_h);
  CHECK(fabs((L.vol_x + L.vol_w / 2.0) - (L.mute_x + L.mute_w / 2.0)) <= 1.0);
  hit = bp_ui_hit(&L, L.mute_x + L.mute_w / 2.0, L.mute_y + L.mute_h / 2.0, &frac);
  CHECK(hit == BP_UI_HIT_MUTE);
  double vcx = L.vol_x + L.vol_w / 2.0;
  double vtop = L.vol_y + L.vol_h * 0.16;
  double vbot = L.vol_y + L.vol_h - 9.0; // above the mute stamp hit area
  hit = bp_ui_hit(&L, vcx, vtop, &frac);
  CHECK(hit == BP_UI_HIT_VOLUME);
  CHECK(frac > 0.8 && fabs(frac - bp_ui_volume_fraction(&L, vcx, vtop)) < 1e-9);
  hit = bp_ui_hit(&L, vcx, vbot, &frac);
  CHECK(hit == BP_UI_HIT_VOLUME);
  CHECK(frac < 0.2 && fabs(frac - bp_ui_volume_fraction(&L, vcx, vbot)) < 1e-9);
  // Padded hover zone: a few pixels outside the flyout/speaker keep it open, far away closes.
  CHECK(bp_ui_volume_hover_zone(&L, vcx, L.vol_y - 3.0));
  CHECK(bp_ui_volume_hover_zone(&L, vcx, L.vol_y - 8.0));
  CHECK(!bp_ui_volume_hover_zone(&L, vcx, L.vol_y - 40.0));
  CHECK(bp_ui_volume_hover_zone(&L, L.vol_x - 3.0, L.vol_y + L.vol_h * 0.5));
  CHECK(!bp_ui_volume_hover_zone(&L, L.vol_x - 40.0, L.vol_y + L.vol_h * 0.5));
  CHECK(bp_ui_volume_hover_zone(&L, vcx, L.mute_y + L.mute_h + 3.0));
  CHECK(!bp_ui_volume_hover_zone(&L, vcx, L.mute_y + L.mute_h + 60.0));
  // Timeline positions.
  double ty = L.track_y + L.track_h / 2.0;
  hit = bp_ui_hit(&L, L.track_x + L.track_w * 0.25, ty, &frac);
  CHECK(hit == BP_UI_HIT_TIMELINE);
  CHECK(fabs(frac - 0.25) < 0.01);
  hit = bp_ui_hit(&L, L.track_x + L.track_w * 0.75, ty, &frac);
  CHECK(hit == BP_UI_HIT_TIMELINE);
  CHECK(fabs(frac - 0.75) < 0.01);
  hit = bp_ui_hit(&L, L.track_x + L.track_w + 2.0, ty, &frac);
  CHECK(hit == BP_UI_HIT_TIMELINE);
  CHECK(frac > 0.999);
  // Video area clicks toggle playback.
  hit = bp_ui_hit(&L, 400.0, 200.0, &frac);
  CHECK(hit == BP_UI_HIT_VIDEO);

  // Small and huge windows keep sane geometry.
  BpUiLayout small = bp_ui_layout(640, 360, 1000000000ull, 1000);
  CHECK(fabs(small.unit - 0.7) < 1e-9 && small.scale == 1);
  CHECK(abs(small.bar_h - 34) <= 1 && small.track_w >= 16 && small.bar_y + small.bar_h == 360);
  BpUiLayout big = bp_ui_layout(3840, 2160, 1000000000ull, 2000);
  CHECK(fabs(big.unit - 2.1) < 1e-9 && big.scale == 2);
  CHECK(abs(big.bar_h - 84) <= 1 && big.track_w > 500 && big.bar_y + big.bar_h == 2160);

  // Speed labels and cycle order.
  char label[16];
  bp_ui_speed_label(1000, label, sizeof(label));
  CHECK(strcmp(label, "1x") == 0);
  bp_ui_speed_label(1500, label, sizeof(label));
  CHECK(strcmp(label, "1.5x") == 0);
  bp_ui_speed_label(250, label, sizeof(label));
  CHECK(strcmp(label, "0.25x") == 0);
  bp_ui_speed_label(2000, label, sizeof(label));
  CHECK(strcmp(label, "2x") == 0);
  uint32_t s = 250;
  for (int i = 0; i < BP_UI_SPEED_COUNT; i++) s = bp_ui_next_speed(s);
  CHECK(s == 250);
  CHECK(bp_ui_next_speed(1000) == 1500);

  // Drawing touches the bottom control bar and leaves the top frame untouched.
  int w = 640, h = 360, stride = w * 4;
  uint8_t *buf = calloc((size_t)stride * (size_t)h, 1);
  CHECK(buf != NULL);
  L = bp_ui_layout(w, h, 3000000000ull, 1000);
  bp_ui_draw(buf, stride, &L, 1500000000ull, 3000000000ull, 1000, 0, BP_UI_HIT_PLAY, 0, 0.5,
             0, -1, NULL);
  int top_nonzero = 0;
  for (int i = 0; i < stride * 100; i++) top_nonzero += buf[i] != 0;
  CHECK(top_nonzero == 0);
  int bar_nonzero = 0;
  for (int y = L.bar_y; y < h; y++)
    for (int x = 0; x < stride; x++) bar_nonzero += buf[(size_t)y * stride + x] != 0;
  CHECK(bar_nonzero > 1000);
  // Pixels are opaque after blending.
  int alpha_ok = 1;
  for (int y = L.bar_y; y < h; y++)
    for (int x = 0; x < w; x++) alpha_ok &= buf[(size_t)y * stride + x * 4 + 3] == 255;
  CHECK(alpha_ok);
  free(buf);

  // Premultiplied RGBA overlay strip for GPU compositing: blood-red play button, paper text.
  int ow = 640, oh = bp_ui_overlay_height(ow, 360, 0, 0, 0);
  CHECK(oh > 20 && oh < 360);
  uint8_t *ov = calloc((size_t)ow * (size_t)oh * 4u, 1);
  CHECK(ov != NULL);
  bp_ui_draw_overlay(ov, ow * 4, ow, 360, 1500000000ull, 3000000000ull, 1000, 0, 0, 0, 0.5, 0,
                     -1, NULL);
  int blood = 0;
  for (int i = 0; i < ow * oh; i++) {
    uint8_t r = ov[i * 4], g = ov[i * 4 + 1], b = ov[i * 4 + 2], a = ov[i * 4 + 3];
    if (a > 200 && r > 150 && g < 90 && b < 90) blood++;
  }
  CHECK(blood > 100); // blood-drop button / progress fill in premultiplied RGBA order
  free(ov);

  // Speed list pop-up: sits above the speed button, lists every speed and hit-tests rows.
  BpUiMenu M = bp_ui_menu(&L);
  CHECK(M.count == BP_UI_SPEED_COUNT);
  CHECK(abs(M.item_h - 14) <= 1); // 70% of the old 20 px rows at 360p
  CHECK(M.x >= 0 && M.x + M.w <= w);
  CHECK(M.y >= 0 && M.y + M.h < L.speed_y);
  CHECK(M.y + M.h > L.bar_y); // overlaps the frame above the bar
  for (int i = 0; i < M.count; i++) {
    double my = M.y + M.pad + i * M.item_h + M.item_h * 0.5;
    CHECK(bp_ui_menu_item_at(&L, M.x + M.w * 0.5, my) == i);
  }
  CHECK(bp_ui_menu_item_at(&L, M.x + M.w * 0.5, M.y - 4) == -1);
  CHECK(bp_ui_menu_item_at(&L, 10, 10) == -1);
  int oh2 = bp_ui_overlay_height(ow, 360, 1, 0, 0);
  CHECK(oh2 > oh);
  uint8_t *ov2 = calloc((size_t)ow * (size_t)oh2 * 4u, 1);
  CHECK(ov2 != NULL);
  bp_ui_draw_overlay(ov2, ow * 4, ow, 360, 1500000000ull, 3000000000ull, 1000, 0,
                     BP_UI_HIT_SPEED_ITEM, 0, 0.5, 1, 3, NULL);
  int sel_red = 0;
  for (int i = 0; i < ow * oh2; i++) {
    uint8_t r = ov2[i * 4], g = ov2[i * 4 + 1], b = ov2[i * 4 + 2], a = ov2[i * 4 + 3];
    if (a > 200 && r > 150 && g < 90 && b < 90) sel_red++;
  }
  CHECK(sel_red > 200); // selected row + speed pill drawn as red ink stamps
  free(ov2);
  // Menu must still fit vertically in a tiny window.
  BpUiLayout tiny = bp_ui_layout(320, 180, 1000000000ull, 1000);
  BpUiMenu TM = bp_ui_menu(&tiny);
  CHECK(TM.y >= 0 && TM.y + TM.h <= 180);

  // Settings panel drawn in the overlay strip: taller strip, renders without crashing.
  int oh3 = bp_ui_overlay_height(ow, 360, 0, 1, 0);
  CHECK(oh3 > oh && oh3 <= 360);
  int ohv = bp_ui_overlay_height(ow, 360, 0, 0, 1);
  CHECK(ohv > oh && ohv < 360); // vertical volume flyout extends the GPU overlay strip
  uint8_t *ovv = calloc((size_t)ow * (size_t)ohv * 4u, 1);
  CHECK(ovv != NULL);
  BpUiSettingsView vv;
  memset(&vv, 0, sizeof(vv));
  vv.volume_pct = 65;
  vv.volume_open = 1;
  bp_ui_draw_overlay(ovv, ow * 4, ow, 360, 1500000000ull, 3000000000ull, 1000, 0,
                     BP_UI_HIT_MUTE, 0, 0.5, 0, -1, &vv);
  int fly_red = 0;
  for (int i = 0; i < ow * ohv; i++) {
    uint8_t r = ovv[i * 4], g = ovv[i * 4 + 1], b = ovv[i * 4 + 2], a = ovv[i * 4 + 3];
    if (a > 150 && r > 100 && g < 90 && b < 100) fly_red++;
  }
  CHECK(fly_red > 100); // glossy vertical volume tube in the premultiplied overlay
  free(ovv);
  uint8_t *ov3 = calloc((size_t)ow * (size_t)oh3 * 4u, 1);
  CHECK(ov3 != NULL);
  BpUiSettingsView sv;
  memset(&sv, 0, sizeof(sv));
  sv.open = 1;
  sv.hover_action = BP_UI_SETTINGS_HIT_UI_PLUS;
  sv.ui_scale_pct = 70;
  sv.volume_pct = 80;
  sv.auto_hide_ms = 2500;
  sv.saved = 1;
  sv.muted = 1; // mute stamp draws as a red ink stamp with slash
  bp_ui_draw_overlay(ov3, ow * 4, ow, 360, 1500000000ull, 3000000000ull, 1000, 0,
                     BP_UI_HIT_SETTINGS, 0, 0.5, 0, -1, &sv);
  int panel_red = 0;
  for (int i = 0; i < ow * oh3; i++) {
    uint8_t r = ov3[i * 4], g = ov3[i * 4 + 1], b = ov3[i * 4 + 2], a = ov3[i * 4 + 3];
    if (a > 180 && r > 150 && g < 90 && b < 90) panel_red++;
  }
  CHECK(panel_red > 100);
  free(ov3);
  // Play-button blood fluid: press splashes/grabs (animating), release settles to rest.
  bp_ui_fluid_reset();
  CHECK(!bp_ui_fluid_animating());
  bp_ui_play_press(0.2, 0.1);
  CHECK(bp_ui_fluid_animating());
  bp_ui_play_move(1.0, 0.0);
  for (int i = 0; i < 10; i++) bp_ui_fluid_step(0.016);
  CHECK(bp_ui_fluid_animating());
  bp_ui_play_release();
  for (int i = 0; i < 400; i++) bp_ui_fluid_step(0.02);
  CHECK(!bp_ui_fluid_animating());
  // Pulled blob renders liquid pixels without crashing (shm path).
  bp_ui_fluid_reset();
  bp_ui_play_press(0.2, 0.1);
  bp_ui_play_move(1.0, 0.0);
  for (int i = 0; i < 12; i++) bp_ui_fluid_step(0.016);
  BpUiLayout fl = bp_ui_layout(640, 360, 3000000000ull, 1000);
  uint8_t *fbuf = calloc((size_t)640 * 360 * 4u, 1);
  CHECK(fbuf != NULL);
  BpUiSettingsView fsv;
  memset(&fsv, 0, sizeof(fsv));
  fsv.volume_pct = 100;
  bp_ui_draw(fbuf, 640 * 4, &fl, 1500000000ull, 3000000000ull, 1000, 0, BP_UI_HIT_PLAY, 0, 0.5,
             0, -1, &fsv);
  int liquid = 0;
  for (int i = 0; i < 640 * 360; i++) {
    uint8_t r = fbuf[i * 4 + 2], g = fbuf[i * 4 + 1], b = fbuf[i * 4];
    if (r > 150 && g < 90 && b < 110) liquid++;
  }
  CHECK(liquid > 300);
  free(fbuf);
  bp_ui_play_release();
  bp_ui_fluid_reset();

  // Volume slider is hidden until the speaker icon is hovered (volume_open), then shown as a
  // glossy liquid blood stream with its own drop handle.
  BpUiLayout vl = bp_ui_layout(1280, 720, 3000000000ull, 1000);
  uint8_t *vbuf = calloc((size_t)1280 * 720 * 4u, 1);
  CHECK(vbuf != NULL);
  for (int i = 0; i < 1280 * 720; i++) {
    vbuf[i * 4 + 0] = 46;
    vbuf[i * 4 + 1] = 40;
    vbuf[i * 4 + 2] = 34;
    vbuf[i * 4 + 3] = 255;
  }
  BpUiSettingsView hv;
  memset(&hv, 0, sizeof(hv));
  hv.volume_pct = 130; // 130% = 65% of the 0..200% tube height
  hv.volume_open = 0;
  int vy0 = vl.vol_y + (int)(vl.vol_h * 0.25);
  int vy1 = vl.vol_y + (int)(vl.vol_h * 0.70); // stays above the bar hairline
  bp_ui_draw(vbuf, 1280 * 4, &vl, 1500000000ull, 3000000000ull, 1000, 0, BP_UI_HIT_MUTE, 0, 0.5,
             0, -1, &hv);
  int vred_closed = 0;
  for (int y = vy0; y <= vy1; y++)
    for (int x = vl.vol_x + 2; x < vl.vol_x + vl.vol_w - 2; x++) {
      uint8_t r = vbuf[(size_t)y * 1280 * 4 + x * 4 + 2];
      uint8_t g = vbuf[(size_t)y * 1280 * 4 + x * 4 + 1];
      uint8_t b = vbuf[(size_t)y * 1280 * 4 + x * 4];
      vred_closed += (r > 120 && g < 100 && b < 110);
    }
  CHECK(vred_closed == 0); // slider hidden: popup area above the bar is untouched
  hv.volume_open = 1;
  bp_ui_draw(vbuf, 1280 * 4, &vl, 1500000000ull, 3000000000ull, 1000, 0, BP_UI_HIT_MUTE, 0, 0.5,
             0, -1, &hv);
  int vred_open = 0;
  for (int y = vy0; y <= vy1; y++)
    for (int x = vl.vol_x + 2; x < vl.vol_x + vl.vol_w - 2; x++) {
      uint8_t r = vbuf[(size_t)y * 1280 * 4 + x * 4 + 2];
      uint8_t g = vbuf[(size_t)y * 1280 * 4 + x * 4 + 1];
      uint8_t b = vbuf[(size_t)y * 1280 * 4 + x * 4];
      vred_open += (r > 120 && g < 100 && b < 110);
    }
  CHECK(vred_open > 120);
  free(vbuf);

  // Compact context menu geometry, item hit testing, drawing and full-height GPU overlay.
  BpUiLayout cl = bp_ui_layout(1280, 720, 3000000000ull, 1000);
  BpUiContext C = bp_ui_context(&cl, 1270.0, 710.0);
  CHECK(C.x >= 0 && C.y >= 0 && C.x + C.w <= 1280 && C.y + C.h <= 720);
  CHECK(C.count == BP_UI_CTX_COUNT && C.w > 20 && C.h > C.item_h);
  int ctx_hit = bp_ui_context_item_at(&C, C.x + 4.0, C.y + C.pad + C.item_h * 2.5);
  CHECK(ctx_hit == 2);
  CHECK(bp_ui_context_item_at(&C, C.x - 5.0, C.y + 5.0) == -1);
  CHECK(bp_ui_context_item_at(&C, C.x + 4.0, C.y + C.pad + C.item_h * 6.5) == BP_UI_CTX_SETTINGS);
  CHECK(bp_ui_context_item_at(&C, C.x + 4.0, C.y + C.pad + C.item_h * 3.5) == BP_UI_CTX_AUDIO_TRACK);
  int oh_ctx = bp_ui_overlay_height(1280, 720, 0, 0, 0);
  CHECK(oh_ctx > 0);
  uint8_t *cbuf = calloc((size_t)1280 * 720 * 4u, 1);
  CHECK(cbuf != NULL);
  BpUiSettingsView csv;
  memset(&csv, 0, sizeof(csv));
  csv.volume_pct = 100;
  bp_ui_set_context(1, 1270.0, 710.0, 2);
  bp_ui_draw(cbuf, 1280 * 4, &cl, 1500000000ull, 3000000000ull, 1000, 0, 0, 0, 0.0, 0, -1,
             &csv);
  int ctx_red = 0;
  for (int y = C.y; y < C.y + C.h; y++)
    for (int x = C.x; x < C.x + C.w; x++) {
      uint8_t r = cbuf[(size_t)y * 1280 * 4 + x * 4 + 2];
      uint8_t g = cbuf[(size_t)y * 1280 * 4 + x * 4 + 1];
      if (r > 110 && g < 90) ctx_red++;
    }
  CHECK(ctx_red > 150); // hovered row is a red ink stamp
  int oh_ctx_full = bp_ui_overlay_height(1280, 720, 0, 0, 0);
  CHECK(oh_ctx_full == 720); // overlay covers the whole window so the menu can sit anywhere
  bp_ui_set_context(0, 0.0, 0.0, -1);
  free(cbuf);

  // Subtitle plate: draws above the controls and expands the GPU overlay strip when active.
  BpUiLayout sl = bp_ui_layout(640, 360, 3000000000ull, 1000);
  int oh_plain = bp_ui_overlay_height(640, 360, 0, 0, 0);
  bp_ui_set_subtitle("Hello from the <i>blood</i> sidecar!\nSecond line wraps well");
  CHECK(bp_ui_subtitle_active());
  int oh_sub = bp_ui_overlay_height(640, 360, 0, 0, 0);
  CHECK(oh_sub > oh_plain);
  uint8_t *sbuf = calloc((size_t)640 * 360 * 4u, 1);
  CHECK(sbuf != NULL);
  BpUiSettingsView ssv;
  memset(&ssv, 0, sizeof(ssv));
  ssv.volume_pct = 100;
  bp_ui_draw(sbuf, 640 * 4, &sl, 1500000000ull, 3000000000ull, 1000, 0, 0, 0, 0.0, 0, -1,
             &ssv);
  int sub_paper = 0;
  for (int y = sl.bar_y - 90; y < sl.bar_y - 10; y++)
    for (int x = 80; x < 560; x++) {
      uint8_t r = sbuf[(size_t)y * 640 * 4 + x * 4 + 2];
      uint8_t g = sbuf[(size_t)y * 640 * 4 + x * 4 + 1];
      uint8_t b = sbuf[(size_t)y * 640 * 4 + x * 4];
      if (r > 200 && g > 190 && b > 170) sub_paper++;
    }
  CHECK(sub_paper > 80); // Anton paper glyphs rendered in the subtitle plate
  bp_ui_set_subtitle("");
  CHECK(!bp_ui_subtitle_active());
  CHECK(bp_ui_overlay_height(640, 360, 0, 0, 0) == oh_plain);
  // Bitmap subtitle layer (styled ASS / bitmap cues): drawn instead of the text plate.
  uint8_t bmp[8 * 4 * 4];
  for (int i = 0; i < 8 * 4; i++) {
    bmp[i * 4 + 0] = 255;
    bmp[i * 4 + 1] = 40;
    bmp[i * 4 + 2] = 40;
    bmp[i * 4 + 3] = 255;
  }
  bp_ui_set_subtitle_bitmap(bmp, 8, 4);
  CHECK(bp_ui_subtitle_bitmap_active() && bp_ui_subtitle_active());
  int oh_bmp = bp_ui_overlay_height(640, 360, 0, 0, 0);
  CHECK(oh_bmp > oh_plain);
  bp_ui_set_subtitle_style(150, 40);
  memset(sbuf, 0, (size_t)640 * 360 * 4u);
  bp_ui_draw(sbuf, 640 * 4, &sl, 1500000000ull, 3000000000ull, 1000, 0, 0, 0, 0.0, 0, -1,
             &ssv);
  int bmp_red = 0;
  for (int i = 0; i < 640 * 360; i++) {
    if (sbuf[i * 4 + 2] > 180 && sbuf[i * 4 + 1] < 100) bmp_red++;
  }
  CHECK(bmp_red > 200);
  bp_ui_set_subtitle_style(100, 0);
  bp_ui_set_subtitle_bitmap(NULL, 0, 0);
  CHECK(!bp_ui_subtitle_bitmap_active() && !bp_ui_subtitle_active());
  CHECK(bp_ui_overlay_height(640, 360, 0, 0, 0) == oh_plain);
  free(sbuf);

  // Changing the runtime UI scale resizes the layout (100% = original controls).
  bp_ui_set_scale(1.0);
  BpUiLayout full = bp_ui_layout(1280, 720, 3000000000ull, 1000);
  CHECK(fabs(full.unit - 2.0) < 1e-9);
  CHECK(abs(full.bar_h - 84) <= 1 && full.glyph_h == 20);
  bp_ui_set_scale(0.7);
  BpUiLayout back = bp_ui_layout(1280, 720, 3000000000ull, 1000);
  CHECK(abs(back.bar_h - 59) <= 1);

  if (fails) return 1;
  printf("ui_test ok\n");
  return 0;
}
