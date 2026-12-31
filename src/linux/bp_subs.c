// Subtitle tracks: sidecar SRT/WebVTT parsing and embedded FFmpeg subtitle decoding into
// plain UTF-8 cue lists. The session queries the active cue text at the current media time
// and hands it to the UI for ink-styled rendering.
#include "bp_internal.h"
#include "bp_ui.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <strings.h>
#ifdef BP_HAVE_LIBASS
#include <ass/ass.h>
#endif

#define BP_MAX_SUBS 16
#define BP_SUB_MAX_CUES 40000

typedef struct {
  int64_t start_ns;
  int64_t end_ns;
  char *text;    // plain UTF-8 text (NULL for bitmap-only cues)
  uint8_t *rgba; // straight-alpha RGBA bitmap (PGS/VobSub/DVB) or NULL
  int bw, bh;
} BpCue;

typedef struct {
  int used;
  uint64_t id;
  BpCue *cues;
  size_t count;
  size_t cap;
#ifdef BP_HAVE_LIBASS
  ASS_Library *ass_lib;
  ASS_Renderer *ass_renderer;
  ASS_Track *ass_track;
#endif
} BpSubs;

static BpSubs g_subs[BP_MAX_SUBS];
static uint64_t g_next_sub = 0;

BP_EXPORT uint64_t bloodplayer_subtitle_free(uint64_t handle);

static BpSubs *sub_lookup(uint64_t id) {
  if (!id) return NULL;
  for (int i = 0; i < BP_MAX_SUBS; i++) {
    if (g_subs[i].used && g_subs[i].id == id) return &g_subs[i];
  }
  return NULL;
}

static const char *ff_err(int errnum) {
  static _Thread_local char buf[128];
  av_strerror(errnum, buf, sizeof(buf));
  return buf;
}

static uint64_t sub_alloc(void) {
  for (int i = 0; i < BP_MAX_SUBS; i++) {
    if (g_subs[i].used) continue;
    memset(&g_subs[i], 0, sizeof(g_subs[i]));
    g_subs[i].used = 1;
    g_subs[i].id = ++g_next_sub;
    return g_subs[i].id;
  }
  bp_set_error("subtitle: too many loaded tracks (max %d)", BP_MAX_SUBS);
  return 0;
}

// Strip ASS override blocks {...}, HTML-ish tags <...>, and decode common entities. Converts
// literal \N / \n sequences to real newlines. Returns a heap string or NULL when empty.
static char *clean_cue_text(const char *src) {
  if (!src) return NULL;
  // ASS/SSA dialogue lines arrive as "Dialogue: Layer,Start,End,Style,Name,MarginL,MarginR,
  // MarginV,Effect,Text" — keep only the Text field (after the 9th comma).
  if (strncasecmp(src, "Dialogue:", 9) == 0) {
    const char *p = src + 9;
    int commas = 0;
    while (*p && commas < 9) {
      if (*p == ',') commas++;
      p++;
    }
    if (commas == 9) src = p;
  }
  size_t n = strlen(src);
  char *out = malloc(n + 1);
  if (!out) return NULL;
  size_t o = 0;
  for (size_t i = 0; i < n;) {
    char c = src[i];
    if (c == '{') {
      size_t j = i + 1;
      while (j < n && src[j] != '}') j++;
      if (j < n) {
        i = j + 1;
        continue;
      }
    }
    if (c == '<') {
      size_t j = i + 1;
      while (j < n && src[j] != '>') j++;
      if (j < n) {
        i = j + 1;
        continue;
      }
    }
    if (c == '\\' && i + 1 < n && (src[i + 1] == 'N' || src[i + 1] == 'n')) {
      out[o++] = '\n';
      i += 2;
      continue;
    }
    if (c == '&') {
      if (strncasecmp(src + i, "&amp;", 5) == 0) {
        out[o++] = '&';
        i += 5;
        continue;
      }
      if (strncasecmp(src + i, "&lt;", 4) == 0) {
        out[o++] = '<';
        i += 4;
        continue;
      }
      if (strncasecmp(src + i, "&gt;", 4) == 0) {
        out[o++] = '>';
        i += 4;
        continue;
      }
      if (strncasecmp(src + i, "&nbsp;", 6) == 0) {
        out[o++] = ' ';
        i += 6;
        continue;
      }
    }
    if (c == '\r') {
      i++;
      continue;
    }
    out[o++] = c;
    i++;
  }
  // Trim leading/trailing whitespace and collapse blank lines.
  size_t a = 0, b = o;
  while (a < b && isspace((unsigned char)out[a])) a++;
  while (b > a && isspace((unsigned char)out[b - 1])) b--;
  size_t w = 0;
  int nl_run = 0;
  for (size_t i = a; i < b; i++) {
    char c = out[i];
    if (c == '\n') {
      nl_run++;
      if (nl_run > 1) continue;
    } else {
      nl_run = 0;
    }
    out[w++] = c;
  }
  while (w > 0 && isspace((unsigned char)out[w - 1])) w--;
  out[w] = '\0';
  if (w == 0) {
    free(out);
    return NULL;
  }
  return out;
}

static void sub_push_cue(BpSubs *sb, int64_t start_ns, int64_t end_ns, const char *text) {
  if (!sb || sb->count >= BP_SUB_MAX_CUES || !text) return;
  char *clean = clean_cue_text(text);
  if (!clean) return;
  if (end_ns <= start_ns) end_ns = start_ns + 3000000000ll;
  if (start_ns < 0) start_ns = 0;
  if (sb->count == sb->cap) {
    size_t ncap = sb->cap ? sb->cap * 2 : 64;
    BpCue *nc = realloc(sb->cues, ncap * sizeof(BpCue));
    if (!nc) {
      free(clean);
      return;
    }
    sb->cues = nc;
    sb->cap = ncap;
  }
  sb->cues[sb->count++] = (BpCue){start_ns, end_ns, clean, NULL, 0, 0};
}

static void sub_push_bitmap(BpSubs *sb, int64_t start_ns, int64_t end_ns, uint8_t *rgba,
                            int w, int h) {
  if (!sb || !rgba || w <= 0 || h <= 0 || sb->count >= BP_SUB_MAX_CUES) {
    free(rgba);
    return;
  }
  if (end_ns <= start_ns) end_ns = start_ns + 3000000000ll;
  if (start_ns < 0) start_ns = 0;
  if (sb->count == sb->cap) {
    size_t ncap = sb->cap ? sb->cap * 2 : 64;
    BpCue *nc = realloc(sb->cues, ncap * sizeof(BpCue));
    if (!nc) {
      free(rgba);
      return;
    }
    sb->cues = nc;
    sb->cap = ncap;
  }
  BpCue *c = &sb->cues[sb->count++];
  memset(c, 0, sizeof(*c));
  c->start_ns = start_ns;
  c->end_ns = end_ns;
  c->rgba = rgba;
  c->bw = w;
  c->bh = h;
}

// Locate the active cue (latest start <= t; bounded walk over overlaps).
static const BpCue *cue_at(const BpSubs *sb, int64_t t_ns) {
  if (!sb || sb->count == 0) return NULL;
  if (t_ns < 0) t_ns = 0;
  size_t lo = 0, hi = sb->count;
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (sb->cues[mid].start_ns <= t_ns)
      lo = mid + 1;
    else
      hi = mid;
  }
  if (lo == 0) return NULL;
  size_t idx = lo;
  while (idx > 0) {
    idx--;
    const BpCue *c = &sb->cues[idx];
    if (t_ns >= c->start_ns && t_ns < c->end_ns) return c;
    if (t_ns - c->end_ns > 30000000000ll && idx + 8 < lo) break;
    if (lo - idx > 32) break;
  }
  return NULL;
}

#ifdef BP_HAVE_LIBASS
static void sub_ass_quiet(int level, const char *fmt, va_list va, void *data) {
  (void)level;
  (void)fmt;
  (void)va;
  (void)data;
}

static int sub_ass_init(BpSubs *sb) {
  if (sb->ass_lib) return sb->ass_renderer != NULL;
  sb->ass_lib = ass_library_init();
  if (!sb->ass_lib) return 0;
  ass_set_message_cb(sb->ass_lib, sub_ass_quiet, NULL);
  ass_set_extract_fonts(sb->ass_lib, 1);
  ass_set_fonts_dir(sb->ass_lib, NULL);
  sb->ass_renderer = ass_renderer_init(sb->ass_lib);
  if (!sb->ass_renderer) return 0;
  ass_set_frame_size(sb->ass_renderer, 1280, 720);
  ass_set_storage_size(sb->ass_renderer, 1280, 720);
  ass_set_fonts(sb->ass_renderer, NULL, "sans-serif", ASS_FONTPROVIDER_AUTODETECT, NULL, 1);
  return 1;
}

static void blit_alpha(uint8_t *dst, int dw, int dh, const uint8_t *mask, int sw, int sh,
                       int stride, int ox, int oy, uint32_t color) {
  unsigned sr = (color >> 24) & 255u, sg = (color >> 16) & 255u, sb = (color >> 8) & 255u;
  for (int y = 0; y < sh; y++) {
    int py = oy + y;
    if (py < 0 || py >= dh) continue;
    const uint8_t *row = mask + (size_t)y * (size_t)stride;
    for (int x = 0; x < sw; x++) {
      int px = ox + x;
      if (px < 0 || px >= dw) continue;
      unsigned sa = row[x];
      if (!sa) continue;
      uint8_t *d = dst + ((size_t)py * (size_t)dw + (size_t)px) * 4u;
      unsigned da = d[3];
      unsigned oa = sa + (da * (255u - sa)) / 255u;
      if (!oa) continue;
      d[0] = (uint8_t)((sr * sa + d[0] * da * (255u - sa) / 255u) / oa);
      d[1] = (uint8_t)((sg * sa + d[1] * da * (255u - sa) / 255u) / oa);
      d[2] = (uint8_t)((sb * sa + d[2] * da * (255u - sa) / 255u) / oa);
      d[3] = (uint8_t)(oa > 255u ? 255u : oa);
    }
  }
}

// Render the current ASS frame with libass, crop to the non-transparent bounding box, and hand
// it to the UI bitmap layer. Falls back to text/cleared when there is nothing to show.
static uint64_t sub_apply_ass(BpSubs *sb, int64_t t_ns) {
  int changed = 0;
  ASS_Image *img = ass_render_frame(sb->ass_renderer, sb->ass_track,
                                    (long long)(t_ns / 1000000ll), &changed);
  if (!img) {
    bp_ui_set_subtitle("");
    bp_ui_set_subtitle_bitmap(NULL, 0, 0);
    return 0;
  }
  int minx = 1280, miny = 720, maxx = 0, maxy = 0;
  for (ASS_Image *im = img; im; im = im->next) {
    if (im->w <= 0 || im->h <= 0) continue;
    if (im->dst_x < minx) minx = im->dst_x;
    if (im->dst_y < miny) miny = im->dst_y;
    if (im->dst_x + im->w > maxx) maxx = im->dst_x + im->w;
    if (im->dst_y + im->h > maxy) maxy = im->dst_y + im->h;
  }
  if (maxx <= minx || maxy <= miny) {
    bp_ui_set_subtitle("");
    bp_ui_set_subtitle_bitmap(NULL, 0, 0);
    return 0;
  }
  if (minx < 0) minx = 0;
  if (miny < 0) miny = 0;
  if (maxx > 1280) maxx = 1280;
  if (maxy > 720) maxy = 720;
  int w = maxx - minx, h = maxy - miny;
  if (w <= 0 || h <= 0) {
    bp_ui_set_subtitle("");
    bp_ui_set_subtitle_bitmap(NULL, 0, 0);
    return 0;
  }
  uint8_t *canvas = calloc((size_t)w * (size_t)h * 4u, 1);
  if (!canvas) return 0;
  for (ASS_Image *im = img; im; im = im->next) {
    if (im->w <= 0 || im->h <= 0) continue;
    blit_alpha(canvas, w, h, im->bitmap, im->w, im->h, im->stride, im->dst_x - minx,
               im->dst_y - miny, im->color);
  }
  bp_ui_set_subtitle("");
  bp_ui_set_subtitle_bitmap(canvas, w, h);
  free(canvas);
  return 0;
}
#endif

static int cue_cmp(const void *a, const void *b) {
  const BpCue *x = a, *y = b;
  if (x->start_ns < y->start_ns) return -1;
  if (x->start_ns > y->start_ns) return 1;
  if (x->end_ns < y->end_ns) return -1;
  if (x->end_ns > y->end_ns) return 1;
  return 0;
}

// Parse "HH:MM:SS,mmm", "MM:SS.mmm" or "SS.mmm". Returns ns or -1.
static int64_t parse_stamp(const char *s, size_t len) {
  char buf[64];
  while (len > 0 && isspace((unsigned char)*s)) {
    s++;
    len--;
  }
  while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
  if (len == 0 || len >= sizeof(buf)) return -1;
  memcpy(buf, s, len);
  buf[len] = '\0';
  for (size_t i = 0; i < len; i++) {
    if (buf[i] == ',') buf[i] = '.';
  }
  char *dot = strchr(buf, '.');
  long ms = 0;
  if (dot) {
    char *frac = dot + 1;
    size_t fl = strlen(frac);
    long scale = 1000;
    // Convert fractional part (1-3 digits) to milliseconds.
    size_t take = fl < 3 ? fl : 3;
    long fv = 0;
    for (size_t i = 0; i < take; i++) {
      if (!isdigit((unsigned char)frac[i])) return -1;
      fv = fv * 10 + (frac[i] - '0');
    }
    for (size_t i = take; i < 3; i++) fv *= 10;
    ms = (fv * scale) / 1000;
    *dot = '\0';
  }
  long parts[3] = {0, 0, 0};
  int np = 0;
  char *p = buf;
  while (np < 3) {
    char *colon = strchr(p, ':');
    if (colon) *colon = '\0';
    if (*p == '\0') return -1;
    char *end = NULL;
    long v = strtol(p, &end, 10);
    if (!end || *end != '\0' || v < 0) return -1;
    parts[np++] = v;
    if (!colon) break;
    p = colon + 1;
  }
  long h = 0, m = 0, sec = 0;
  if (np == 3) {
    h = parts[0];
    m = parts[1];
    sec = parts[2];
  } else if (np == 2) {
    m = parts[0];
    sec = parts[1];
  } else {
    sec = parts[0];
  }
  int64_t total_ms = ((int64_t)h * 3600 + (int64_t)m * 60 + (int64_t)sec) * 1000 + ms;
  return total_ms * 1000000ll;
}

static int parse_sidecar_text(BpSubs *sb, char *text, size_t len) {
  // Strip UTF-8 BOM.
  size_t start = 0;
  if (len >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
      (unsigned char)text[2] == 0xBF)
    start = 3;
  // Line table (in place).
  size_t pos = start;
  size_t nlines = 0;
  for (size_t i = start; i < len; i++)
    if (text[i] == '\n') nlines++;
  nlines += 2;
  char **lines = calloc(nlines, sizeof(char *));
  if (!lines) return -1;
  size_t nl = 0;
  while (pos <= len) {
    size_t e = pos;
    while (e < len && text[e] != '\n') e++;
    if (e < len) {
      text[e] = '\0';
      if (e > pos && text[e - 1] == '\r') text[e - 1] = '\0';
    }
    lines[nl++] = text + pos;
    if (e >= len) break;
    pos = e + 1;
  }
  lines[nl] = NULL;

  size_t i = 0;
  while (i < nl) {
    char *line = lines[i];
    // Skip WebVTT headers / NOTE / STYLE / REGION blocks.
    if (strncasecmp(line, "WEBVTT", 6) == 0 || strncasecmp(line, "NOTE", 4) == 0 ||
        strncasecmp(line, "STYLE", 5) == 0 || strncasecmp(line, "REGION", 6) == 0) {
      while (i < nl && lines[i][0] != '\0') i++;
      i++;
      continue;
    }
    char *arrow = strstr(line, "-->");
    if (!arrow) {
      i++;
      continue;
    }
    int64_t st = parse_stamp(line, (size_t)(arrow - line));
    char *after = arrow + 3;
    while (*after && isspace((unsigned char)*after)) after++;
    size_t alen = 0;
    while (after[alen] && !isspace((unsigned char)after[alen])) alen++;
    int64_t en = parse_stamp(after, alen);
    i++;
    if (st < 0 || en < 0) continue;
    // Collect cue text lines until blank line.
    size_t cap = 256, used = 0;
    char *body = malloc(cap);
    if (!body) break;
    body[0] = '\0';
    while (i < nl && lines[i][0] != '\0') {
      // Stop if another timing line starts directly (malformed file without blank line).
      if (strstr(lines[i], "-->")) break;
      size_t l = strlen(lines[i]);
      if (used + l + 2 > cap) {
        while (used + l + 2 > cap) cap *= 2;
        char *nb = realloc(body, cap);
        if (!nb) break;
        body = nb;
      }
      if (used > 0) body[used++] = '\n';
      memcpy(body + used, lines[i], l);
      used += l;
      body[used] = '\0';
      i++;
    }
    sub_push_cue(sb, st, en, body);
    free(body);
  }
  free(lines);
  return 0;
}

// Fallback ASS/SSA text parser for builds without libass: pull Dialogue lines into plain
// text cues (styling tags are stripped by clean_cue_text), so .ass sidecars still render in
// the Anton plate.
static void parse_ass_text(BpSubs *sb, char *text) {
  char *save = NULL;
  for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    while (*line == ' ' || *line == '\t' || *line == '\r') line++;
    if (strncasecmp(line, "Dialogue:", 9) != 0) continue;
    char *p = line + 9;
    char *fields[10];
    int nf = 0;
    fields[nf++] = p;
    while (*p && nf < 10) {
      if (*p == ',') {
        *p = '\0';
        fields[nf++] = p + 1;
      }
      p++;
    }
    if (nf < 10) continue;
    int64_t st = parse_stamp(fields[1], strlen(fields[1]));
    int64_t en = parse_stamp(fields[2], strlen(fields[2]));
    if (st < 0 || en < 0) continue;
    sub_push_cue(sb, st, en, fields[9]);
  }
}

BP_EXPORT uint64_t bloodplayer_subtitle_load_sidecar(const uint8_t *path, uint64_t path_len) {
  bp_clear_error();
  char *p = bp_strdup_slice(path, path_len, "subtitle path");
  if (!p) return 0;
  FILE *f = fopen(p, "rb");
  if (!f) {
    bp_set_error("subtitle open %s: %s", p, strerror(errno));
    free(p);
    return 0;
  }
  if (fseek(f, 0, SEEK_END) != 0) {
    fclose(f);
    free(p);
    bp_set_error("subtitle: cannot seek file");
    return 0;
  }
  long sz = ftell(f);
  if (sz < 0 || sz > (64l << 20)) {
    fclose(f);
    free(p);
    bp_set_error("subtitle: file too large");
    return 0;
  }
  rewind(f);
  char *text = malloc((size_t)sz + 1);
  if (!text) {
    fclose(f);
    free(p);
    bp_set_error("subtitle: out of memory");
    return 0;
  }
  size_t got = fread(text, 1, (size_t)sz, f);
  fclose(f);
  text[got] = '\0';
  uint64_t id = sub_alloc();
  BpSubs *sb = sub_lookup(id);
  if (!sb) {
    free(text);
    free(p);
    return 0;
  }
#ifdef BP_HAVE_LIBASS
  // Styled ASS/SSA sidecars: let libass parse and render styling, fonts, positioning.
  if ((strcasestr(text, "Dialogue:") != NULL &&
       (strcasestr(text, "[Script Info]") != NULL || strcasestr(text, "[Events]") != NULL)) &&
      sub_ass_init(sb)) {
    sb->ass_track = ass_read_file(sb->ass_lib, p, NULL);
    if (sb->ass_track) {
      free(text);
      free(p);
      return id;
    }
  }
#endif
  free(p);
  if (parse_sidecar_text(sb, text, got) != 0) {
    free(text);
    (void)bloodplayer_subtitle_free(id);
    bp_set_error("subtitle: out of memory");
    return 0;
  }
  if (sb->count == 0 && strcasestr(text, "Dialogue:") != NULL) {
    parse_ass_text(sb, text);
  }
  free(text);
  if (sb->count > 1) qsort(sb->cues, sb->count, sizeof(BpCue), cue_cmp);
  return id;
}

// Convert decoded subtitle bitmap rects (PGS/VobSub/DVB) into a tight RGBA image. Returns 1
// when at least one bitmap rect was present (canvas in *out, caller frees).
static int bitmap_from_rects(AVSubtitle *sub, uint8_t **out, int *ow, int *oh) {
  *out = NULL;
  *ow = *oh = 0;
  int minx = 0x7fffffff, miny = 0x7fffffff, maxx = -0x7fffffff, maxy = -0x7fffffff;
  int count = 0;
  for (unsigned i = 0; i < sub->num_rects; i++) {
    AVSubtitleRect *r = sub->rects[i];
    if (!r || r->type != SUBTITLE_BITMAP || r->w <= 0 || r->h <= 0 || !r->data[0] || !r->data[1])
      continue;
    int rx = r->x > 0 && r->x < 8192 ? r->x : 0;
    int ry = r->y > 0 && r->y < 8192 ? r->y : 0;
    if (rx < minx) minx = rx;
    if (ry < miny) miny = ry;
    if (rx + r->w > maxx) maxx = rx + r->w;
    if (ry + r->h > maxy) maxy = ry + r->h;
    count++;
  }
  if (count == 0 || maxx <= minx || maxy <= miny) return 0;
  int w = maxx - minx, h = maxy - miny;
  if (w > 8192) w = 8192;
  if (h > 8192) h = 8192;
  uint8_t *canvas = calloc((size_t)w * (size_t)h * 4u, 1);
  if (!canvas) return 0;
  for (unsigned i = 0; i < sub->num_rects; i++) {
    AVSubtitleRect *r = sub->rects[i];
    if (!r || r->type != SUBTITLE_BITMAP || r->w <= 0 || r->h <= 0 || !r->data[0] || !r->data[1])
      continue;
    int rx = (r->x > 0 && r->x < 8192 ? r->x : 0) - minx;
    int ry = (r->y > 0 && r->y < 8192 ? r->y : 0) - miny;
    const uint32_t *palette = (const uint32_t *)r->data[1];
    int ncol = r->nb_colors > 0 ? r->nb_colors : 256;
    for (int y = 0; y < r->h; y++) {
      int py = ry + y;
      if (py < 0 || py >= h) continue;
      const uint8_t *src = r->data[0] + (size_t)y * (size_t)r->linesize[0];
      for (int x = 0; x < r->w; x++) {
        int px = rx + x;
        if (px < 0 || px >= w) continue;
        unsigned idx = src[x];
        if ((int)idx >= ncol) continue;
        uint32_t c = palette[idx]; // 0xAARRGGBB
        unsigned sa = (c >> 24) & 255u;
        if (!sa) continue;
        unsigned sr = (c >> 16) & 255u, sg = (c >> 8) & 255u, sb = c & 255u;
        uint8_t *d = canvas + ((size_t)py * (size_t)w + (size_t)px) * 4u;
        unsigned da = d[3];
        unsigned oa = sa + (da * (255u - sa)) / 255u;
        if (!oa) continue;
        d[0] = (uint8_t)((sr * sa + d[0] * da * (255u - sa) / 255u) / oa);
        d[1] = (uint8_t)((sg * sa + d[1] * da * (255u - sa) / 255u) / oa);
        d[2] = (uint8_t)((sb * sa + d[2] * da * (255u - sa) / 255u) / oa);
        d[3] = (uint8_t)(oa > 255u ? 255u : oa);
      }
    }
  }
  *out = canvas;
  *ow = w;
  *oh = h;
  return 1;
}

BP_EXPORT uint64_t bloodplayer_subtitle_load_embedded(uint64_t media, uint64_t ordinal) {
  bp_clear_error();
  int stream_idx = bp_media_sub_stream(media, (int)ordinal);
  const char *path = bp_media_path(media);
  if (stream_idx < 0 || !path) {
    bp_set_error("subtitle: no embedded subtitle track %llu", (unsigned long long)ordinal);
    return 0;
  }
  AVFormatContext *fmt = avformat_alloc_context();
  if (!fmt) {
    bp_set_error("subtitle: out of memory");
    return 0;
  }
  AVDictionary *opts = NULL;
  av_dict_set(&opts, "reconnect", "1", 0);
  av_dict_set(&opts, "reconnect_streamed", "1", 0);
  av_dict_set(&opts, "reconnect_delay_max", "2", 0);
  av_dict_set(&opts, "rw_timeout", "15000000", 0);
  int r = avformat_open_input(&fmt, path, NULL, &opts);
  av_dict_free(&opts);
  if (r < 0) {
    bp_set_error("subtitle open %s: %s", path, ff_err(r));
    if (fmt) avformat_close_input(&fmt);
    return 0;
  }
  r = avformat_find_stream_info(fmt, NULL);
  if (r < 0) {
    bp_set_error("subtitle find_stream_info: %s", ff_err(r));
    avformat_close_input(&fmt);
    return 0;
  }
  if (stream_idx >= (int)fmt->nb_streams ||
      fmt->streams[stream_idx]->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) {
    bp_set_error("subtitle: embedded stream %d vanished", stream_idx);
    avformat_close_input(&fmt);
    return 0;
  }
  AVStream *st = fmt->streams[stream_idx];
  int64_t st_off = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
  const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
  if (!codec && st->codecpar->codec_id == AV_CODEC_ID_MOV_TEXT) {
    // MP4 timed text (mov_text): each packet starts with one or more big-endian u16 length
    // prefixed UTF-8 strings. Decode directly (the minimal FFmpeg build omits this decoder).
    uint64_t id = sub_alloc();
    BpSubs *sb = sub_lookup(id);
    if (!sb) {
      avformat_close_input(&fmt);
      return 0;
    }
    AVPacket *pkt = av_packet_alloc();
    for (;;) {
      if (!pkt) break;
      int rr = av_read_frame(fmt, pkt);
      if (rr < 0) break;
      if (pkt->stream_index != stream_idx) {
        av_packet_unref(pkt);
        continue;
      }
      int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
      int64_t start_ns = ts != AV_NOPTS_VALUE
                             ? av_rescale_q(ts - st_off, st->time_base,
                                            (AVRational){1, 1000000000})
                             : 0;
      int64_t dur = pkt->duration > 0 ? pkt->duration : 0;
      if (dur == 0) dur = av_rescale_q(3000, (AVRational){1, 1000}, st->time_base);
      int64_t end_ns = av_rescale_q(ts != AV_NOPTS_VALUE ? ts + dur - st_off : dur,
                                    st->time_base, (AVRational){1, 1000000000});
      size_t off = 0;
      while (off + 2 <= (size_t)pkt->size) {
        size_t slen = ((size_t)pkt->data[off] << 8) | (size_t)pkt->data[off + 1];
        off += 2;
        if (slen == 0) continue;
        if (off + slen > (size_t)pkt->size) slen = (size_t)pkt->size - off;
        char *tmp = malloc(slen + 1);
        if (tmp) {
          memcpy(tmp, pkt->data + off, slen);
          tmp[slen] = '\0';
          sub_push_cue(sb, start_ns, end_ns, tmp);
          free(tmp);
        }
        off += slen;
      }
      av_packet_unref(pkt);
    }
    if (pkt) av_packet_free(&pkt);
    avformat_close_input(&fmt);
    if (sb->count > 1) qsort(sb->cues, sb->count, sizeof(BpCue), cue_cmp);
    return id;
  }
  if (!codec) {
    bp_set_error("subtitle: no decoder for %s", avcodec_get_name(st->codecpar->codec_id));
    avformat_close_input(&fmt);
    return 0;
  }
  AVCodecContext *dec = avcodec_alloc_context3(codec);
  if (!dec) {
    bp_set_error("subtitle: out of memory");
    avformat_close_input(&fmt);
    return 0;
  }
  r = avcodec_parameters_to_context(dec, st->codecpar);
  if (r < 0) {
    bp_set_error("subtitle parameters: %s", ff_err(r));
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return 0;
  }
  dec->pkt_timebase = st->time_base;
  r = avcodec_open2(dec, codec, NULL);
  if (r < 0) {
    bp_set_error("subtitle decoder %s: %s", codec->name, ff_err(r));
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return 0;
  }
  uint64_t id = sub_alloc();
  BpSubs *sb = sub_lookup(id);
  if (!sb) {
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return 0;
  }
#ifdef BP_HAVE_LIBASS
  if ((st->codecpar->codec_id == AV_CODEC_ID_ASS || st->codecpar->codec_id == AV_CODEC_ID_SSA) &&
      sub_ass_init(sb)) {
    sb->ass_track = ass_new_track(sb->ass_lib);
    if (sb->ass_track && st->codecpar->extradata && st->codecpar->extradata_size > 0)
      ass_process_codec_private(sb->ass_track, (const char *)st->codecpar->extradata,
                                st->codecpar->extradata_size);
  }
#endif
  AVPacket *pkt = av_packet_alloc();
  AVSubtitle sub;
  int eof_flushed = 0;
  for (;;) {
    memset(&sub, 0, sizeof(sub));
    if (!pkt) break;
    int rr = av_read_frame(fmt, pkt);
    if (rr == AVERROR_EOF) {
      if (eof_flushed) break;
      eof_flushed = 1;
      av_packet_unref(pkt);
      int got = 0;
      int dr = avcodec_decode_subtitle2(dec, &sub, &got, pkt);
      if (got) {
        // Flushed cue: keep text if any.
        if (sub.num_rects > 0) {
          const char *t = sub.rects[0]->ass ? sub.rects[0]->ass : sub.rects[0]->text;
          sub_push_cue(sb, 0, 3000000000ll, t);
        }
        avsubtitle_free(&sub);
      }
      (void)dr;
      break;
    }
    if (rr < 0) break;
    if (pkt->stream_index != stream_idx) {
      av_packet_unref(pkt);
      continue;
    }
#ifdef BP_HAVE_LIBASS
    if (sb->ass_track) {
      int64_t ts0 = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
      long long t_ms = ts0 != AV_NOPTS_VALUE
                           ? av_rescale_q(ts0 - st_off, st->time_base, (AVRational){1, 1000})
                           : 0;
      long long dur_ms = pkt->duration > 0
                             ? av_rescale_q(pkt->duration, st->time_base, (AVRational){1, 1000})
                             : 3000;
      ass_process_chunk(sb->ass_track, (const char *)pkt->data, pkt->size, t_ms, dur_ms);
    }
#endif
    int got = 0;
    int dr = avcodec_decode_subtitle2(dec, &sub, &got, pkt);
    if (got) {
      int64_t pkt_ns = 0;
      int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
      if (ts != AV_NOPTS_VALUE)
        pkt_ns = av_rescale_q(ts - st_off, st->time_base, (AVRational){1, 1000000000});
      int64_t start_ns = pkt_ns + (int64_t)sub.start_display_time * 1000000ll;
      int64_t end_ns = pkt_ns + (int64_t)sub.end_display_time * 1000000ll;
      if (end_ns <= start_ns) end_ns = start_ns + 3000000000ll;
      uint8_t *bmp = NULL;
      int bw = 0, bh = 0;
      if (bitmap_from_rects(&sub, &bmp, &bw, &bh)) {
        sub_push_bitmap(sb, start_ns, end_ns, bmp, bw, bh);
      } else {
      // Combine all text rects into one cue.
      size_t cap = 512, used = 0;
      char *body = malloc(cap);
      if (body) {
        body[0] = '\0';
        int ass_stream = st->codecpar->codec_id == AV_CODEC_ID_ASS ||
                         st->codecpar->codec_id == AV_CODEC_ID_SSA;
        for (unsigned i = 0; i < sub.num_rects; i++) {
          const char *t = sub.rects[i]->text;
          int from_ass_field = 0;
          if ((!t || !*t) && sub.rects[i]->ass) {
            t = sub.rects[i]->ass;
            from_ass_field = 1;
          }
          if (!t || !*t) continue;
          // ASS dialogue payloads are "Dialogue: Layer,Start,End,Style,Name,MarginL,MarginR,
          // MarginV,Effect,Text"; prepend the prefix when FFmpeg handed us only the payload.
          const char *prefix = "";
          if (from_ass_field && ass_stream && strncasecmp(t, "Dialogue:", 9) != 0) {
            int commas = 0;
            for (const char *q = t; *q; q++)
              if (*q == ',') commas++;
            if (commas >= 9) prefix = "Dialogue: ";
          }
          size_t pl = strlen(prefix), l = strlen(t);
          if (used + pl + l + 2 > cap) {
            while (used + pl + l + 2 > cap) cap *= 2;
            char *nb = realloc(body, cap);
            if (!nb) break;
            body = nb;
          }
          if (used > 0) body[used++] = '\n';
          if (pl) memcpy(body + used, prefix, pl);
          used += pl;
          memcpy(body + used, t, l);
          used += l;
          body[used] = '\0';
        }
        if (used > 0) sub_push_cue(sb, start_ns, end_ns, body);
        free(body);
      }
      }
      avsubtitle_free(&sub);
    }
    (void)dr;
    av_packet_unref(pkt);
  }
  if (pkt) av_packet_free(&pkt);
  avcodec_free_context(&dec);
  avformat_close_input(&fmt);
  if (sb->count > 1) qsort(sb->cues, sb->count, sizeof(BpCue), cue_cmp);
  return id;
}

BP_EXPORT uint64_t bloodplayer_subtitle_free(uint64_t handle) {
  BpSubs *sb = sub_lookup(handle);
  if (!sb) return 0;
  for (size_t i = 0; i < sb->count; i++) {
    free(sb->cues[i].text);
    free(sb->cues[i].rgba);
  }
  free(sb->cues);
#ifdef BP_HAVE_LIBASS
  if (sb->ass_track) ass_free_track(sb->ass_track);
  if (sb->ass_renderer) ass_renderer_done(sb->ass_renderer);
  if (sb->ass_lib) ass_library_done(sb->ass_lib);
#endif
  memset(sb, 0, sizeof(*sb));
  return 0;
}

BP_EXPORT uint64_t bloodplayer_subtitle_count(uint64_t handle) {
  BpSubs *sb = sub_lookup(handle);
  return sb ? (uint64_t)sb->count : 0;
}

BP_EXPORT uint64_t bloodplayer_subtitle_text(uint64_t handle, int64_t t_ns, uint8_t *out,
                                             uint64_t cap) {
  BpSubs *sb = sub_lookup(handle);
  if (!sb || !out || cap == 0) return 0;
  const BpCue *c = cue_at(sb, t_ns);
  if (!c || !c->text) return 0;
  size_t len = strlen(c->text);
  if (len > cap) len = (size_t)cap;
  memcpy(out, c->text, len);
  return (uint64_t)len;
}

// Push the subtitle layer for time t_ns into the UI: plain text into the Anton plate, bitmap
// cues (PGS/DVB/VobSub) or libass-styled ASS into the bitmap layer. Called every present.
BP_EXPORT uint64_t bloodplayer_subtitle_apply(uint64_t handle, int64_t t_ns) {
  BpSubs *sb = sub_lookup(handle);
  if (!sb) {
    bp_ui_set_subtitle("");
    bp_ui_set_subtitle_bitmap(NULL, 0, 0);
    return 0;
  }
#ifdef BP_HAVE_LIBASS
  if (sb->ass_track && sb->ass_renderer) return sub_apply_ass(sb, t_ns);
#endif
  const BpCue *c = cue_at(sb, t_ns);
  if (!c) {
    bp_ui_set_subtitle("");
    bp_ui_set_subtitle_bitmap(NULL, 0, 0);
    return 0;
  }
  if (c->rgba && c->bw > 0 && c->bh > 0) {
    bp_ui_set_subtitle("");
    bp_ui_set_subtitle_bitmap(c->rgba, c->bw, c->bh);
  } else {
    bp_ui_set_subtitle_bitmap(NULL, 0, 0);
    bp_ui_set_subtitle(c->text ? c->text : "");
  }
  return 0;
}
