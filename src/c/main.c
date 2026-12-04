// Timers — bar-based multi-timer app for Pebble Time 2 (emery, 200x228).
// Design: "Timer — v4, alerts & menus" mockup.
//
// Face: date / weather / clock header, then up to three timer bars sorted by
// time remaining. Each bar: total on the left, remaining centered, finish
// time on the right; the colored fill sweeps left toward alert tick marks,
// inverting the content it passes under. UP/DOWN select, SELECT play/pause,
// hold SELECT for actions, BACK for presets, BACK again exits.
//
// One wakeup is kept for the earliest upcoming alert/end across all timers,
// scheduled 2s early so the app is foreground when the vibe fires.

#include <pebble.h>

// --- geometry (emery 200x228) ----------------------------------------------
#define SCREEN_W 200
#define SCREEN_H 228
#define DATE_Y 5
#define WX_Y 32
#define CLK_Y 59
#define HAIR_Y 112
#define SLOT_Y0 116
#define SLOT_H 36
#define SLOT_GAP 2
#define BAR_X 5          // caret gutter width
#define BAR_W (SCREEN_W - BAR_X)
#define INNER_X (BAR_X + 1)
#define INNER_Y 1
#define INNER_W (BAR_W - 2)
#define INNER_H (SLOT_H - 2)
#define BANNER_H 18

// --- colors ----------------------------------------------------------------
#define C_ACCENT GColorFromHEX(0x00AAFF)
#define C_RED    GColorFromHEX(0xFF0055)
#define C_ORANGE GColorFromHEX(0xFFAA00)
#define C_DIM    GColorLightGray
#define C_HAIR   GColorDarkGray

static const uint32_t TIMER_COLORS[3] = {0x00AAFF, 0xFFAA00, 0x00FF55};

// --- model -----------------------------------------------------------------
#define MAX_TIMERS 3
#define MAX_ALERTS 4
#define DONE_HOLD_S 30
#define MAX_DUR (9 * 3600 + 59 * 60 + 59)

enum { ALERT_PCT = 0, ALERT_ABS = 1 };
enum { PAT_SHORT = 0, PAT_LONG, PAT_DOUBLE, PAT_TRIPLE, PAT_COUNT, PAT_END };

static const char *PATTERN_NAMES[] = {"short", "long", "double", "triple"};

typedef struct __attribute__((packed)) {
  uint8_t type;     // ALERT_PCT | ALERT_ABS
  uint8_t pattern;  // PAT_*
  uint16_t value;   // percent 1..99, or seconds remaining
} Alert;

typedef struct __attribute__((packed)) {
  uint8_t used;
  uint8_t color;       // index into TIMER_COLORS
  uint8_t paused;
  uint8_t repeat;      // repeat end vibe until dismissed
  uint8_t end_silent;  // END alert silenced
  uint8_t dismissed;
  uint8_t alert_count;
  uint8_t countdown;   // built-in short vibe at 3, 2, 1 s remaining
  int32_t dur;            // seconds
  int32_t ends_at;        // epoch; valid while running
  int32_t remain_paused;  // seconds; valid while paused
  int32_t done_at;        // epoch; 0 = not done
  int32_t preset_dur;     // preset this timer was started from
  Alert alerts[MAX_ALERTS];
} Timer;

// Presets persist their whole alert profile: configure alerts once on a
// 15:00 timer and every future 15:00 starts the same way.
#define MAX_PRESET_SLOTS 16
typedef struct __attribute__((packed)) {
  int32_t dur;
  Alert alerts[MAX_ALERTS];
  uint8_t alert_count, end_silent, repeat, countdown;
} Preset;
static Preset s_presets[MAX_PRESET_SLOTS];
static int s_preset_count;

static Timer s_timers[MAX_TIMERS];
static int s_prev_remain[MAX_TIMERS];
static int s_sel;  // selected display row 0..2 — may be an empty "+" slot
static int s_disp_pos[MAX_TIMERS];  // display row of each timer, set in layout

// wake banner (auto-woken pre-alert state), shown inside the timer's bar
static bool s_banner_active;
static time_t s_banner_time;
static uint8_t s_banner_pattern;  // PAT_* or PAT_END
static uint8_t s_banner_kind;     // 0 = user alert, 1 = end approaching
static int s_banner_timer = -1;

// fired-alert flash: replaces remaining/ETA inside the bar for 3 s
static int s_flash_timer = -1;
static time_t s_flash_until;
static char s_flash_text[28];

static bool s_blink;  // 2 Hz phase for DONE / banner pulse

// --- windows / layers ------------------------------------------------------
static Window *s_main_window;
static Layer *s_base_layer;
static Layer *s_slot_layer[MAX_TIMERS];
static Layer *s_fill_layer[MAX_TIMERS];

static Window *s_presets_window;
static MenuLayer *s_presets_menu;

static Window *s_action_window;
static Layer *s_action_layer;
static int s_action_sel;
static int s_action_timer = -1;

static Window *s_alerts_window;
static MenuLayer *s_alerts_menu;
static int s_alerts_timer = -1;

static Window *s_confirm_window;
static Layer *s_confirm_layer;

static Window *s_aedit_window;
static Layer *s_aedit_layer;
static int s_aedit_sel;
static int s_aedit_idx = -1;  // alert index within timer

static Window *s_editor_window;
static Layer *s_editor_layer;
static int s_ed_field, s_ed_h, s_ed_m, s_ed_s;
static const char *s_ed_title;
static void (*s_ed_cb)(int seconds);

static AppTimer *s_blink_timer;
static AppTimer *s_repeat_timer;

// weather
static int s_wx_temp = -1000, s_wx_hi = -1000, s_wx_lo = -1000, s_wx_icon = -1;

// fonts
static GFont s_font_g14, s_font_g14b, s_font_g18b, s_font_g24b, s_font_g28b;
static GFont s_font_leco20, s_font_leco26, s_font_leco32, s_font_leco36, s_font_leco42;

static void prv_layout_slots(void);
static void prv_schedule_repeat_vibe(void);
static void prv_alert_spec_str(const Timer *t, const Alert *a, char *spec, size_t slen,
                               char *resolved, size_t rlen);

static void prv_upper(char *s) {
  for (; *s; s++)
    if (*s >= 'a' && *s <= 'z') *s -= 32;
}

// --- helpers ---------------------------------------------------------------
static int prv_remaining(const Timer *t) {
  if (!t->used) return 0;
  if (t->done_at) return 0;
  if (t->paused) return t->remain_paused;
  return t->ends_at - (int32_t)time(NULL);
}

static time_t prv_eta(const Timer *t) {
  if (t->paused) return time(NULL) + t->remain_paused;
  return t->ends_at;
}

static void prv_fmt_dur(int s, char *buf, size_t len) {
  if (s < 0) s = 0;
  int h = s / 3600, m = (s % 3600) / 60, x = s % 60;
  if (h) snprintf(buf, len, "%d:%02d:%02d", h, m, x);
  else snprintf(buf, len, "%d:%02d", m, x);
}

static void prv_fmt_clock(time_t when, char *buf, size_t len, bool with_ampm) {
  // always 12-hour, per taste
  struct tm *tm = localtime(&when);
  int h = tm->tm_hour % 12;
  if (!h) h = 12;
  if (with_ampm)
    snprintf(buf, len, "%d:%02d%s", h, tm->tm_min, tm->tm_hour < 12 ? "a" : "p");
  else
    snprintf(buf, len, "%d:%02d", h, tm->tm_min);
}

static int prv_alert_resolved(const Timer *t, const Alert *a) {
  if (a->type == ALERT_PCT) return (int)((int64_t)t->dur * a->value / 100);
  return a->value;
}

static void prv_sort_alerts(Timer *t) {
  // firing order: largest seconds-remaining first
  for (int i = 1; i < t->alert_count; i++) {
    Alert a = t->alerts[i];
    int ra = prv_alert_resolved(t, &a), j = i - 1;
    while (j >= 0 && prv_alert_resolved(t, &t->alerts[j]) < ra) {
      t->alerts[j + 1] = t->alerts[j];
      j--;
    }
    t->alerts[j + 1] = a;
  }
}


// display order: used timers sorted by remaining ascending
static int prv_display_order(int order[MAX_TIMERS]) {
  int n = 0;
  for (int i = 0; i < MAX_TIMERS; i++)
    if (s_timers[i].used) order[n++] = i;
  for (int i = 1; i < n; i++) {
    int v = order[i], rv = prv_remaining(&s_timers[v]), j = i - 1;
    while (j >= 0 && prv_remaining(&s_timers[order[j]]) > rv) {
      order[j + 1] = order[j];
      j--;
    }
    order[j + 1] = v;
  }
  return n;
}

static int prv_pos_of(int idx) {
  int order[MAX_TIMERS];
  int n = prv_display_order(order);
  for (int p = 0; p < n; p++)
    if (order[p] == idx) return p;
  return 0;
}

// timer under the selection, or -1 when an empty "+" row is selected
static int prv_sel_timer(void) {
  int order[MAX_TIMERS];
  int n = prv_display_order(order);
  return (s_sel >= 0 && s_sel < n) ? order[s_sel] : -1;
}

static GColor prv_timer_color(const Timer *t) {
  if (t->done_at || prv_remaining(t) <= 60) return C_RED;
  return GColorFromHEX(TIMER_COLORS[t->color]);
}

// --- presets ---------------------------------------------------------------
static void prv_preset_defaults(Preset *p, int dur) {
  memset(p, 0, sizeof(*p));
  p->dur = dur;
  p->countdown = 1;  // built-in 3-2-1 on by default
  p->repeat = 1;     // END repeats until dismissed by default
  if (dur > 20) {
    p->alerts[0] = (Alert){.type = ALERT_ABS, .pattern = PAT_SHORT, .value = 10};
    p->alert_count = 1;
  }
}

static void prv_presets_reset_defaults(void) {
  static const int DEFAULTS[] = {60, 120, 180, 300, 420, 600, 900, 1200, 1800, 2700, 3600};
  s_preset_count = ARRAY_LENGTH(DEFAULTS);
  for (int i = 0; i < s_preset_count; i++)
    prv_preset_defaults(&s_presets[i], DEFAULTS[i]);
}

static Preset *prv_preset_for(int dur) {
  for (int i = 0; i < s_preset_count; i++)
    if (s_presets[i].dur == dur) return &s_presets[i];
  return NULL;
}

static void prv_preset_store_save(void);

// insert sorted by duration; returns NULL when the table is full
static Preset *prv_preset_add(int dur) {
  Preset *e = prv_preset_for(dur);
  if (e) return e;
  if (s_preset_count >= MAX_PRESET_SLOTS) return NULL;
  int i = s_preset_count++;
  while (i > 0 && s_presets[i - 1].dur > dur) {
    s_presets[i] = s_presets[i - 1];
    i--;
  }
  prv_preset_defaults(&s_presets[i], dur);
  prv_preset_store_save();
  return &s_presets[i];
}

static void prv_preset_delete(int dur) {
  for (int i = 0; i < s_preset_count; i++) {
    if (s_presets[i].dur == dur) {
      for (int j = i; j < s_preset_count - 1; j++) s_presets[j] = s_presets[j + 1];
      s_preset_count--;
      prv_preset_store_save();
      return;
    }
  }
}

// copy a timer's alert config back onto the preset it came from
static void prv_sync_profile(const Timer *t) {
  Preset *p = prv_preset_for(t->preset_dur);
  if (!p) return;
  memcpy(p->alerts, t->alerts, sizeof(p->alerts));
  p->alert_count = t->alert_count;
  p->end_silent = t->end_silent;
  p->repeat = t->repeat;
  p->countdown = t->countdown;
  prv_preset_store_save();
}

// --- persistence -----------------------------------------------------------
#define KEY_TIMERS 1
#define KEY_WEATHER 2
#define KEY_PRESETS_A 3
#define KEY_PRESETS_B 4
#define STORE_VERSION 3  // v3: repeat-until-dismissed defaults ON

typedef struct __attribute__((packed)) {
  uint8_t version;
  Timer timers[MAX_TIMERS];
} Store;

typedef struct __attribute__((packed)) {
  int16_t temp, hi, lo, icon;
} WxStore;

static Store s_tstore;  // static: the app stack can't hold persist buffers

static void prv_save(void) {
  s_tstore.version = STORE_VERSION;
  memcpy(s_tstore.timers, s_timers, sizeof(s_timers));
  persist_write_data(KEY_TIMERS, &s_tstore, sizeof(s_tstore));
}

typedef struct __attribute__((packed)) {
  uint8_t version, count;
  Preset p[8];
} PresetsA;
typedef struct __attribute__((packed)) {
  Preset p[8];
} PresetsB;

// persist buffers live at file scope: the app stack is far too small for them
static PresetsA s_ps_a;
static PresetsB s_ps_b;

static void prv_preset_store_save(void) {
  s_ps_a.version = STORE_VERSION;
  s_ps_a.count = s_preset_count;
  memcpy(s_ps_a.p, s_presets, sizeof(s_ps_a.p));
  memcpy(s_ps_b.p, s_presets + 8, sizeof(s_ps_b.p));
  persist_write_data(KEY_PRESETS_A, &s_ps_a, sizeof(s_ps_a));
  persist_write_data(KEY_PRESETS_B, &s_ps_b, sizeof(s_ps_b));
}

static void prv_preset_store_load(void) {
  if (persist_read_data(KEY_PRESETS_A, &s_ps_a, sizeof(s_ps_a)) == (int)sizeof(s_ps_a) &&
      s_ps_a.version == STORE_VERSION && s_ps_a.count <= MAX_PRESET_SLOTS &&
      persist_read_data(KEY_PRESETS_B, &s_ps_b, sizeof(s_ps_b)) == (int)sizeof(s_ps_b)) {
    s_preset_count = s_ps_a.count;
    memcpy(s_presets, s_ps_a.p, sizeof(s_ps_a.p));
    memcpy(s_presets + 8, s_ps_b.p, sizeof(s_ps_b.p));
  } else {
    prv_presets_reset_defaults();
  }
}

static void prv_load(void) {
  if (persist_read_data(KEY_TIMERS, &s_tstore, sizeof(s_tstore)) == (int)sizeof(s_tstore) &&
      s_tstore.version == STORE_VERSION) {
    memcpy(s_timers, s_tstore.timers, sizeof(s_timers));
  }
  prv_preset_store_load();
  WxStore wx;
  if (persist_read_data(KEY_WEATHER, &wx, sizeof(wx)) == (int)sizeof(wx)) {
    s_wx_temp = wx.temp; s_wx_hi = wx.hi; s_wx_lo = wx.lo; s_wx_icon = wx.icon;
  }
}

// --- vibes -----------------------------------------------------------------
static void prv_vibe(uint8_t pattern) {
  static const uint32_t TRIPLE[] = {90, 110, 90, 110, 90};
  static const uint32_t END3[] = {500, 250, 500, 250, 500};
  switch (pattern) {
    case PAT_SHORT: vibes_short_pulse(); break;
    case PAT_LONG: vibes_long_pulse(); break;
    case PAT_DOUBLE: vibes_double_pulse(); break;
    case PAT_TRIPLE:
      vibes_enqueue_custom_pattern((VibePattern){.durations = TRIPLE, .num_segments = 5});
      break;
    case PAT_END:
      vibes_enqueue_custom_pattern((VibePattern){.durations = END3, .num_segments = 5});
      break;
  }
}

static void prv_repeat_vibe_cb(void *data) {
  s_repeat_timer = NULL;
  bool again = false;
  for (int i = 0; i < MAX_TIMERS; i++) {
    Timer *t = &s_timers[i];
    if (t->used && t->done_at && t->repeat && !t->dismissed) again = true;
  }
  if (again) {
    prv_vibe(PAT_END);
    prv_schedule_repeat_vibe();
  }
}

static void prv_schedule_repeat_vibe(void) {
  if (!s_repeat_timer)
    s_repeat_timer = app_timer_register(4000, prv_repeat_vibe_cb, NULL);
}

// Any button press acknowledges repeating done timers. Returns true if the
// press was consumed by the dismissal.
static bool prv_dismiss_repeats(void) {
  bool any = false;
  for (int i = 0; i < MAX_TIMERS; i++) {
    Timer *t = &s_timers[i];
    if (t->used && t->done_at && t->repeat && !t->dismissed) {
      t->dismissed = 1;
      memset(t, 0, sizeof(*t));  // acknowledged: clear the row
      any = true;
    }
  }
  if (any) {
    prv_save();
    prv_layout_slots();
  }
  return any;
}

// --- wakeup ----------------------------------------------------------------
// One wakeup for the earliest upcoming event across all timers, 2s early.
// kind: 0 = user alert, 1 = end approaching (3-2-1 countdown or END itself)
static time_t prv_next_event(uint8_t *pattern_out, int *timer_out, uint8_t *kind_out) {
  time_t now = time(NULL), best = 0;
  uint8_t best_pat = PAT_END, best_kind = 1;
  int best_t = -1;
  for (int i = 0; i < MAX_TIMERS; i++) {
    Timer *t = &s_timers[i];
    if (!t->used || t->paused || t->done_at) continue;
    for (int a = 0; a < t->alert_count; a++) {
      time_t at = t->ends_at - prv_alert_resolved(t, &t->alerts[a]);
      if (at > now && (!best || at < best)) {
        best = at; best_pat = t->alerts[a].pattern; best_t = i; best_kind = 0;
      }
    }
    if (t->countdown) {
      time_t at = t->ends_at - 3;
      if (at > now && (!best || at < best)) {
        best = at; best_pat = PAT_SHORT; best_t = i; best_kind = 1;
      }
    }
    if (t->ends_at > now && (!best || t->ends_at < best)) {
      best = t->ends_at; best_pat = PAT_END; best_t = i; best_kind = 1;
    }
  }
  if (pattern_out) *pattern_out = best_pat;
  if (timer_out) *timer_out = best_t;
  if (kind_out) *kind_out = best_kind;
  return best;
}

static void prv_schedule_wakeup(void) {
  wakeup_cancel_all();
  time_t evt = prv_next_event(NULL, NULL, NULL);
  if (!evt) return;
  time_t now = time(NULL);
  // 2s early; on E_RANGE (another app's wakeup nearby) slide earlier
  static const int OFFSETS[] = {2, 5, 15, 32, 62};
  for (unsigned i = 0; i < ARRAY_LENGTH(OFFSETS); i++) {
    time_t at = evt - OFFSETS[i];
    if (at <= now) at = now + 1;
    if (wakeup_schedule(at, 0, false) >= 0) return;
  }
}

// --- face: header ----------------------------------------------------------
static GPoint prv_polar(GPoint c, int32_t angle, int r) {
  return GPoint(c.x + sin_lookup(angle) * r / TRIG_MAX_RATIO,
                c.y - cos_lookup(angle) * r / TRIG_MAX_RATIO);
}

static void prv_draw_sun(GContext *ctx, GPoint c, GColor fg) {
  graphics_context_set_fill_color(ctx, fg);
  graphics_fill_circle(ctx, c, 4);
  graphics_context_set_stroke_color(ctx, fg);
  graphics_context_set_stroke_width(ctx, 2);
  for (int i = 0; i < 8; i++) {
    int32_t a = TRIG_MAX_ANGLE * i / 8;
    graphics_draw_line(ctx, prv_polar(c, a, 6), prv_polar(c, a, 9));
  }
}

static void prv_draw_cloud(GContext *ctx, GPoint c, GColor fg, GColor bg) {
  GPoint c1 = GPoint(c.x - 5, c.y + 1), c2 = GPoint(c.x + 3, c.y - 1);
  graphics_context_set_fill_color(ctx, fg);
  graphics_fill_circle(ctx, c1, 5);
  graphics_fill_circle(ctx, c2, 7);
  graphics_context_set_fill_color(ctx, bg);
  graphics_fill_circle(ctx, c1, 3);
  graphics_fill_circle(ctx, c2, 5);
  graphics_context_set_stroke_color(ctx, fg);
  graphics_context_set_stroke_width(ctx, 2);
  graphics_draw_line(ctx, GPoint(c1.x - 3, c.y + 6), GPoint(c2.x + 5, c.y + 6));
}

static void prv_draw_wx_icon(GContext *ctx, GPoint c) {
  GColor fg = C_ORANGE, bg = GColorBlack;
  switch (s_wx_icon) {
    case 0: prv_draw_sun(ctx, c, fg); break;
    case 1:
      prv_draw_sun(ctx, GPoint(c.x + 3, c.y - 3), fg);
      prv_draw_cloud(ctx, GPoint(c.x - 2, c.y + 1), GColorWhite, bg);
      break;
    case 2: prv_draw_cloud(ctx, c, GColorWhite, bg); break;
    case 3: {  // rain
      prv_draw_cloud(ctx, GPoint(c.x, c.y - 2), GColorWhite, bg);
      graphics_context_set_stroke_color(ctx, C_ACCENT);
      graphics_context_set_stroke_width(ctx, 2);
      for (int i = -1; i <= 1; i++)
        graphics_draw_line(ctx, GPoint(c.x + i * 5, c.y + 6), GPoint(c.x + i * 5 - 2, c.y + 10));
      break;
    }
    case 4: {  // snow
      prv_draw_cloud(ctx, GPoint(c.x, c.y - 2), GColorWhite, bg);
      graphics_context_set_fill_color(ctx, GColorWhite);
      for (int i = -1; i <= 1; i++)
        graphics_fill_circle(ctx, GPoint(c.x + i * 5, c.y + 8), 1);
      break;
    }
    case 5: {  // thunder
      prv_draw_cloud(ctx, GPoint(c.x, c.y - 2), GColorWhite, bg);
      graphics_context_set_stroke_color(ctx, C_ORANGE);
      graphics_context_set_stroke_width(ctx, 2);
      graphics_draw_line(ctx, GPoint(c.x + 2, c.y + 4), GPoint(c.x - 2, c.y + 8));
      graphics_draw_line(ctx, GPoint(c.x - 2, c.y + 8), GPoint(c.x + 2, c.y + 8));
      graphics_draw_line(ctx, GPoint(c.x + 2, c.y + 8), GPoint(c.x - 1, c.y + 12));
      break;
    }
    case 6: {  // fog
      graphics_context_set_stroke_color(ctx, GColorWhite);
      graphics_context_set_stroke_width(ctx, 2);
      for (int i = 0; i < 3; i++)
        graphics_draw_line(ctx, GPoint(c.x - 8, c.y - 3 + i * 4), GPoint(c.x + 8, c.y - 3 + i * 4));
      break;
    }
    default: break;
  }
}

static void prv_draw_dashed_rect(GContext *ctx, GRect r, GColor col) {
  graphics_context_set_stroke_color(ctx, col);
  graphics_context_set_stroke_width(ctx, 1);
  int x1 = r.origin.x, y1 = r.origin.y;
  int x2 = x1 + r.size.w - 1, y2 = y1 + r.size.h - 1;
  for (int x = x1; x <= x2; x += 6) {
    int e = x + 3 > x2 ? x2 : x + 3;
    graphics_draw_line(ctx, GPoint(x, y1), GPoint(e, y1));
    graphics_draw_line(ctx, GPoint(x, y2), GPoint(e, y2));
  }
  for (int y = y1; y <= y2; y += 6) {
    int e = y + 3 > y2 ? y2 : y + 3;
    graphics_draw_line(ctx, GPoint(x1, y), GPoint(x1, e));
    graphics_draw_line(ctx, GPoint(x2, y), GPoint(x2, e));
  }
}

static void prv_base_update(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);
  time_t now_t = time(NULL);
  struct tm *now = localtime(&now_t);
  char buf[32];

  // date
  static const char *DAYS[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
  static const char *MONS[] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                               "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};
  snprintf(buf, sizeof(buf), "%s  %s %d", DAYS[now->tm_wday], MONS[now->tm_mon], now->tm_mday);
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, buf, s_font_g18b, GRect(0, DATE_Y, bounds.size.w, 24),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);

  // weather: icon + temp + hi/lo, centered as a group
  if (s_wx_temp > -1000) {
    char tbuf[8], hlbuf[12];
    snprintf(tbuf, sizeof(tbuf), "%d\xC2\xB0", s_wx_temp);
    snprintf(hlbuf, sizeof(hlbuf), "%d/%d", s_wx_lo, s_wx_hi);
    GSize tsz = graphics_text_layout_get_content_size(tbuf, s_font_g24b,
        GRect(0, 0, 100, 30), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
    GSize hsz = graphics_text_layout_get_content_size(hlbuf, s_font_g14,
        GRect(0, 0, 100, 20), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
    int iconw = 22, gap = 5;
    int total = iconw + gap + tsz.w + gap + hsz.w;
    int x0 = (bounds.size.w - total) / 2;
    prv_draw_wx_icon(ctx, GPoint(x0 + iconw / 2, WX_Y + 15));
    graphics_context_set_text_color(ctx, GColorWhite);
    graphics_draw_text(ctx, tbuf, s_font_g24b,
                       GRect(x0 + iconw + gap, WX_Y - 1, tsz.w + 4, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    graphics_context_set_text_color(ctx, C_DIM);
    graphics_draw_text(ctx, hlbuf, s_font_g14,
                       GRect(x0 + iconw + gap + tsz.w + gap, WX_Y + 7, hsz.w + 4, 20),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  }

  // clock + seconds — measure with all-8s templates so the centering anchor
  // doesn't shift as proportional LECO digits change every second
  prv_fmt_clock(now_t, buf, sizeof(buf), false);
  char sbuf[4], tclk[12];
  snprintf(sbuf, sizeof(sbuf), "%02d", now->tm_sec);
  snprintf(tclk, sizeof(tclk), "%s", buf);
  for (char *p = tclk; *p; p++)
    if (*p >= '0' && *p <= '9') *p = '8';
  GSize csz = graphics_text_layout_get_content_size(tclk, s_font_leco42,
      GRect(0, 0, 200, 50), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
  GSize ssz = graphics_text_layout_get_content_size("88", s_font_leco20,
      GRect(0, 0, 60, 24), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
  int total = csz.w + 3 + ssz.w;
  int x0 = (bounds.size.w - total) / 2;
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, buf, s_font_leco42, GRect(x0, CLK_Y, csz.w, 48),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
  graphics_context_set_text_color(ctx, C_ACCENT);
  graphics_draw_text(ctx, sbuf, s_font_leco20, GRect(x0 + csz.w + 3, CLK_Y + 23, ssz.w + 4, 24),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);

  // hairline
  graphics_context_set_fill_color(ctx, C_HAIR);
  graphics_fill_rect(ctx, GRect(4, HAIR_Y, bounds.size.w - 8, 1), 0, GCornerNone);

  // empty slots: a "+" row; SELECT on it opens the preset list
  int order[MAX_TIMERS];
  int n = prv_display_order(order);
  int y0 = SLOT_Y0;
  for (int i = n; i < MAX_TIMERS; i++) {
    int y = y0 + i * (SLOT_H + SLOT_GAP);
    if (y >= bounds.size.h) break;
    bool on = i == s_sel;
    GColor c = on ? GColorWhite : GColorFromHEX(0x555555);
    prv_draw_dashed_rect(ctx, GRect(BAR_X, y, BAR_W, SLOT_H), on ? C_DIM : C_HAIR);
    if (on) {
      graphics_context_set_fill_color(ctx, GColorWhite);
      graphics_fill_rect(ctx, GRect(0, y + 2, 3, SLOT_H - 4), 0, GCornerNone);
    }
    graphics_context_set_fill_color(ctx, c);
    int cx = BAR_X + BAR_W / 2, cy = y + SLOT_H / 2;
    graphics_fill_rect(ctx, GRect(cx - 7, cy - 2, 15, 3), 0, GCornerNone);
    graphics_fill_rect(ctx, GRect(cx - 1, cy - 8, 3, 15), 0, GCornerNone);
  }
}

// --- face: timer bars ------------------------------------------------------
static int prv_slot_index(Layer *layer, Layer **arr) {
  for (int i = 0; i < MAX_TIMERS; i++)
    if (arr[i] == layer) return i;
  return -1;
}

// Hour-long durations compact to "1 HR" / "1:30 HR"; under an hour, m:ss.
// (LECO has no letters, so suffixes are drawn separately in gothic.)
static void prv_fmt_dur_compact(int s, char *num, size_t len, const char **suffix) {
  if (s >= 3600) {
    int h = s / 3600, m = (s % 3600) / 60;
    if (m) snprintf(num, len, "%d:%02d", h, m);
    else snprintf(num, len, "%d", h);
    *suffix = "HR";
    return;
  }
  prv_fmt_dur(s, num, len);
  *suffix = NULL;
}

// preset label goes further: round 10+ minute durations show as "10 M"
static void prv_fmt_dur_label(int s, char *num, size_t len, const char **suffix) {
  if (s < 3600 && s >= 600 && s % 60 == 0) {
    snprintf(num, len, "%d", s / 60);
    *suffix = "M";
    return;
  }
  prv_fmt_dur_compact(s, num, len, suffix);
}

static int prv_durstr_w(const char *num, const char *suffix, GFont face) {
  GRect mbox = GRect(0, 0, 200, 34);
  int w = graphics_text_layout_get_content_size(num, face, mbox,
      GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft).w;
  if (suffix)
    w += 3 + graphics_text_layout_get_content_size(suffix, s_font_g14b, mbox,
        GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft).w;
  return w;
}

static void prv_draw_durstr(GContext *ctx, int x, int y, const char *num,
                            const char *suffix, GFont face, int face_y) {
  int wn = graphics_text_layout_get_content_size(num, face, GRect(0, 0, 200, 34),
      GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft).w;
  graphics_draw_text(ctx, num, face, GRect(x, y, wn + 4, 32),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  if (suffix)
    graphics_draw_text(ctx, suffix, s_font_g14b,
                       GRect(x + wn + 3, y + (face_y ? 8 : 11), 30, 16),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
}

// Draw bar content in slot-local coordinates shifted by (dx,dy). Called
// twice per bar: once with white text on the outer layer (offset 0,0), once
// with black text on the clipped fill layer (offset -INNER_X,-INNER_Y, since
// that layer's coordinate origin sits at the fill's top-left) — the fill
// edge inverts everything it passes under.
static void prv_draw_bar_content(GContext *ctx, const Timer *t, GColor text, int dx, int dy) {
  int remain = prv_remaining(t);

  // alert ticks on the bottom edge
  graphics_context_set_fill_color(ctx, text);
  for (int a = 0; a < t->alert_count; a++) {
    int res = prv_alert_resolved(t, &t->alerts[a]);
    if (res <= 0 || res >= t->dur) continue;
    int x = INNER_X + (int)((int64_t)res * INNER_W / t->dur);
    graphics_fill_rect(ctx, GRect(x + dx, INNER_Y + INNER_H - 4 + dy, 2, 4), 0, GCornerNone);
  }

  graphics_context_set_text_color(ctx, text);
  // one LECO face for all three numbers, dropping a size only when the
  // measured strings won't fit (two-digit minutes/hours, h:mm:ss, 10:00+ ETA)
  char lnum[12], cnum[12], rbuf[16];
  const char *lhr, *chr;
  prv_fmt_dur_label(t->dur, lnum, sizeof(lnum), &lhr);
  // remaining compacts too: "10 M" until it drops under ten minutes
  int cremain = remain < 0 ? 0 : remain;
  if (cremain >= 600 && cremain < 3600) {
    snprintf(cnum, sizeof(cnum), "%d", cremain / 60);
    chr = "M";
  } else {
    prv_fmt_dur_compact(cremain, cnum, sizeof(cnum), &chr);
  }
  prv_fmt_clock(prv_eta(t), rbuf, sizeof(rbuf), false);
  if (t->paused) rbuf[0] = 0;  // pause icon replaces the ETA
  // measure the center with an all-8s template: proportional LECO digits
  // would otherwise shift the centering every second
  char tnum[12];
  snprintf(tnum, sizeof(tnum), "%s", cnum);
  for (char *p = tnum; *p; p++)
    if (*p >= '0' && *p <= '9') *p = '8';
  GFont face = s_font_leco26;
  int face_y = 0;
  int wl = 0, wc = 0, wr = 0;
  if (!t->done_at) {
    for (int pass = 0; pass < 2; pass++) {
      wl = prv_durstr_w(lnum, lhr, face);
      wc = prv_durstr_w(tnum, chr, face);
      wr = rbuf[0] ? graphics_text_layout_get_content_size(rbuf, face,
          GRect(0, 0, INNER_W, 34), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft).w : 16;
      if (pass == 0 && wl + wc + wr + 24 > INNER_W) {
        face = s_font_leco20;  // doesn't fit: drop all three a size
        face_y = 3;
        continue;
      }
      break;
    }
  }

  // left: total duration
  prv_draw_durstr(ctx, INNER_X + 5 + dx, INNER_Y + face_y + dy, lnum, lhr, face, face_y);

  // alert banner inside the bar: hides remaining + ETA while it shows
  int ti = (int)(t - s_timers);
  char msg[32] = "";
  if (s_banner_active && ti == s_banner_timer && !t->done_at) {
    int secs = (int)(s_banner_time - time(NULL));
    if (secs < 0) secs = 0;
    if (s_banner_kind == 0)
      snprintf(msg, sizeof(msg), "IN %ds \xC2\xB7 %s", secs, PATTERN_NAMES[s_banner_pattern]);
    else
      snprintf(msg, sizeof(msg), "ENDS IN %ds", secs);
    prv_upper(msg);
  } else if (s_flash_timer == ti && !t->done_at) {
    snprintf(msg, sizeof(msg), "%s", s_flash_text);
  }
  if (msg[0]) {
    graphics_draw_text(ctx, msg, s_font_g18b,
                       GRect(INNER_X + 74 + dx, INNER_Y + 5 + dy, INNER_W - 79, 24),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
    return;
  }

  // DONE sits where the ETA was, replacing remaining AND the ETA
  if (t->done_at) {
    if (s_blink)
      graphics_draw_text(ctx, "DONE", s_font_g28b,
                         GRect(INNER_X + dx, INNER_Y - 3 + dy, INNER_W - 6, 36),
                         GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
    return;
  }

  // right: finish time (no am/pm), or the pause icon while paused
  if (t->paused) {
    int bx = INNER_X + INNER_W - 5 - 14;
    graphics_context_set_fill_color(ctx, text);
    graphics_fill_rect(ctx, GRect(bx + dx, INNER_Y + 9 + dy, 5, 16), 0, GCornerNone);
    graphics_fill_rect(ctx, GRect(bx + 9 + dx, INNER_Y + 9 + dy, 5, 16), 0, GCornerNone);
  } else {
    graphics_draw_text(ctx, rbuf, face,
                       GRect(INNER_X + INNER_W - 97 + dx, INNER_Y + face_y + dy, 92, 32),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  }
  // center: remaining, centered on the bar unless that collides with the
  // side labels — then centered in the gap between them
  int cx = INNER_X + (INNER_W - wc) / 2;
  int lo = INNER_X + 5 + wl + 4, hi = INNER_X + INNER_W - 5 - wr - 4;
  if (cx < lo || cx + wc > hi) cx = lo + (hi - lo - wc) / 2;
  // slot position comes from the stable template; center the live digits in it
  int wc_act = prv_durstr_w(cnum, chr, face);
  prv_draw_durstr(ctx, cx + (wc - wc_act) / 2 + dx, INNER_Y + face_y + dy,
                  cnum, chr, face, face_y);
}

static void prv_slot_update(Layer *layer, GContext *ctx) {
  int i = prv_slot_index(layer, s_slot_layer);
  if (i < 0 || !s_timers[i].used) return;
  Timer *t = &s_timers[i];
  GColor col = prv_timer_color(t);

  if (s_disp_pos[i] == s_sel) {
    graphics_context_set_fill_color(ctx, col);
    graphics_fill_rect(ctx, GRect(0, 2, 3, SLOT_H - 4), 0, GCornerNone);
  }
  graphics_context_set_stroke_color(ctx, col);
  graphics_context_set_stroke_width(ctx, 1);
  graphics_draw_rect(ctx, GRect(BAR_X, 0, BAR_W, SLOT_H));
  prv_draw_bar_content(ctx, t, GColorWhite, 0, 0);
}

static void prv_fill_update(Layer *layer, GContext *ctx) {
  int i = prv_slot_index(layer, s_fill_layer);
  if (i < 0 || !s_timers[i].used) return;
  Timer *t = &s_timers[i];
  graphics_context_set_fill_color(ctx, prv_timer_color(t));
  graphics_fill_rect(ctx, GRect(0, 0, INNER_W, INNER_H), 0, GCornerNone);
  prv_draw_bar_content(ctx, t, GColorBlack, -INNER_X, -INNER_Y);
}

static void prv_layout_slots(void) {
  if (!s_main_window) return;
  int order[MAX_TIMERS];
  int n = prv_display_order(order);

  // selection is a display row; just keep it on screen
  if (s_sel < 0) s_sel = 0;
  if (s_sel >= MAX_TIMERS) s_sel = MAX_TIMERS - 1;

  int y0 = SLOT_Y0;
  bool placed[MAX_TIMERS] = {false, false, false};
  for (int pos = 0; pos < n; pos++) {
    int i = order[pos];
    placed[i] = true;
    s_disp_pos[i] = pos;
    layer_set_hidden(s_slot_layer[i], false);
    layer_set_frame(s_slot_layer[i], GRect(0, y0 + pos * (SLOT_H + SLOT_GAP), SCREEN_W, SLOT_H));
    Timer *t = &s_timers[i];
    int remain = prv_remaining(t);
    int w = t->done_at ? 0 : (int)((int64_t)INNER_W * (remain < 0 ? 0 : remain) / t->dur);
    if (w > INNER_W) w = INNER_W;
    layer_set_frame(s_fill_layer[i], GRect(INNER_X, INNER_Y, w, INNER_H));
    layer_mark_dirty(s_slot_layer[i]);
  }
  for (int i = 0; i < MAX_TIMERS; i++)
    if (!placed[i]) layer_set_hidden(s_slot_layer[i], true);
  layer_mark_dirty(s_base_layer);
}

// --- ticking / alert firing ------------------------------------------------
static void prv_tick(struct tm *tick_time, TimeUnits units) {
  time_t now = time(NULL);
  bool changed = false;

  for (int i = 0; i < MAX_TIMERS; i++) {
    Timer *t = &s_timers[i];
    if (!t->used || t->paused || t->done_at) continue;
    int remain = t->ends_at - (int32_t)now;
    int prev = s_prev_remain[i];
    // alert crossings: vibe + flash the alert inside the bar for 3s
    for (int a = 0; a < t->alert_count; a++) {
      int res = prv_alert_resolved(t, &t->alerts[a]);
      if (res < prev && res >= remain && remain > 0) {
        prv_vibe(t->alerts[a].pattern);
        char spec[20], rbuf[20];
        prv_alert_spec_str(t, &t->alerts[a], spec, sizeof(spec), rbuf, sizeof(rbuf));
        snprintf(s_flash_text, sizeof(s_flash_text), "%s \xC2\xB7 %s",
                 spec, PATTERN_NAMES[t->alerts[a].pattern]);
        prv_upper(s_flash_text);
        s_flash_timer = i;
        s_flash_until = now + 3;
      }
    }
    // built-in 3-2-1 countdown
    if (t->countdown && remain < prev && remain >= 1 && remain <= 3)
      vibes_short_pulse();
    if (remain <= 0 && prev > 0) {
      t->done_at = now;
      t->dismissed = 0;
      if (!t->end_silent) prv_vibe(PAT_END);
      if (t->repeat) prv_schedule_repeat_vibe();
      if (s_banner_active) s_banner_active = false;
      changed = true;
      prv_save();
    }
    s_prev_remain[i] = remain;
  }

  // expire DONE rows after the hold (repeat-until-dismissed rows stay)
  for (int i = 0; i < MAX_TIMERS; i++) {
    Timer *t = &s_timers[i];
    // don't clear a row out from under an open menu that's editing it
    if ((window_stack_contains_window(s_action_window) && i == s_action_timer) ||
        (window_stack_contains_window(s_alerts_window) && i == s_alerts_timer)) continue;
    if (t->used && t->done_at && !(t->repeat && !t->dismissed) &&
        now - t->done_at >= DONE_HOLD_S) {
      memset(t, 0, sizeof(*t));
      changed = true;
      prv_save();
    }
  }

  if (s_banner_active && now >= s_banner_time) s_banner_active = false;
  if (s_flash_timer >= 0 && now >= s_flash_until) s_flash_timer = -1;

  prv_layout_slots();
  (void)changed;
}

static void prv_blink_cb(void *data) {
  s_blink = !s_blink;
  s_blink_timer = app_timer_register(500, prv_blink_cb, NULL);
  bool need = s_banner_active;
  for (int i = 0; i < MAX_TIMERS; i++)
    if (s_timers[i].used && s_timers[i].done_at) need = true;
  if (need && s_main_window) {
    for (int i = 0; i < MAX_TIMERS; i++) layer_mark_dirty(s_slot_layer[i]);
    layer_mark_dirty(s_base_layer);
  }
}

// --- timer operations ------------------------------------------------------
static int prv_free_color(void) {
  for (int c = 0; c < 3; c++) {
    bool taken = false;
    for (int i = 0; i < MAX_TIMERS; i++)
      if (s_timers[i].used && s_timers[i].color == c) taken = true;
    if (!taken) return c;
  }
  return 0;
}

static bool prv_create_from_preset(const Preset *p) {
  int slot = -1;
  for (int i = 0; i < MAX_TIMERS; i++)
    if (!s_timers[i].used) { slot = i; break; }
  if (slot < 0 || p->dur <= 0) {
    vibes_short_pulse();
    return false;
  }
  Timer *t = &s_timers[slot];
  memset(t, 0, sizeof(*t));
  t->color = prv_free_color();  // before marking used, or it counts itself
  t->used = 1;
  t->dur = p->dur;
  t->preset_dur = p->dur;
  t->ends_at = time(NULL) + p->dur;
  memcpy(t->alerts, p->alerts, sizeof(t->alerts));
  t->alert_count = p->alert_count;
  t->end_silent = p->end_silent;
  t->repeat = p->repeat;
  t->countdown = p->countdown;
  s_prev_remain[slot] = p->dur;
  s_sel = prv_pos_of(slot);
  prv_save();
  prv_layout_slots();
  return true;
}

static void prv_pop_to_face(void) {
  while (window_stack_get_top_window() != s_main_window)
    window_stack_pop(false);
}

// --- face clicks -----------------------------------------------------------
static void prv_face_up(ClickRecognizerRef ref, void *ctx) {
  if (prv_dismiss_repeats()) return;
  if (s_sel > 0) s_sel--;
  prv_layout_slots();
}

static void prv_face_down(ClickRecognizerRef ref, void *ctx) {
  if (prv_dismiss_repeats()) return;
  if (s_sel < MAX_TIMERS - 1) s_sel++;
  prv_layout_slots();
}

static void prv_face_select(ClickRecognizerRef ref, void *ctx) {
  if (prv_dismiss_repeats()) return;
  int ti = prv_sel_timer();
  if (ti < 0) {  // empty "+" row: pick a timer to start
    window_stack_push(s_presets_window, true);
    return;
  }
  Timer *t = &s_timers[ti];
  if (t->done_at) {  // acknowledge a finished timer
    memset(t, 0, sizeof(*t));
  } else if (t->paused) {
    t->paused = 0;
    t->ends_at = time(NULL) + t->remain_paused;
    s_prev_remain[ti] = t->remain_paused;
  } else {
    int r = prv_remaining(t);  // read before setting paused, or we read junk
    t->remain_paused = r < 0 ? 0 : r;
    t->paused = 1;
  }
  prv_save();
  prv_layout_slots();
}

// SELECT is raw down/up + long click: play/pause fires on release, and only
// if the press never crossed the long-click threshold — so holding for the
// action menu doesn't pause the timer on the way in.
static bool s_select_long_fired;
static bool s_select_down_seen;  // press began on the face (not a stray
                                 // release from the window that pushed us)

static void prv_face_select_long(ClickRecognizerRef ref, void *ctx) {
  s_select_long_fired = true;
  int ti = prv_sel_timer();
  if (ti < 0) return;
  // quiet a repeating DONE timer without clearing its row
  for (int i = 0; i < MAX_TIMERS; i++)
    if (s_timers[i].used && s_timers[i].done_at) s_timers[i].dismissed = 1;
  s_action_timer = ti;
  s_action_sel = 0;
  window_stack_push(s_action_window, true);
}

static void prv_face_select_down(ClickRecognizerRef ref, void *ctx) {
  s_select_long_fired = false;
  s_select_down_seen = true;
}

static void prv_face_select_up(ClickRecognizerRef ref, void *ctx) {
  bool act = s_select_down_seen && !s_select_long_fired;
  s_select_down_seen = false;
  if (act) prv_face_select(ref, ctx);
}

static void prv_face_back(ClickRecognizerRef ref, void *ctx) {
  if (prv_dismiss_repeats()) return;
  window_stack_pop(true);  // face is the root: BACK exits the app
}

static void prv_face_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_UP, prv_face_up);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_face_down);
  window_raw_click_subscribe(BUTTON_ID_SELECT, prv_face_select_down, prv_face_select_up, NULL);
  window_long_click_subscribe(BUTTON_ID_SELECT, 500, prv_face_select_long, NULL);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_face_back);
}

static void prv_main_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(root);
  s_base_layer = layer_create(bounds);
  layer_set_update_proc(s_base_layer, prv_base_update);
  layer_add_child(root, s_base_layer);
  for (int i = 0; i < MAX_TIMERS; i++) {
    s_slot_layer[i] = layer_create(GRect(0, SLOT_Y0, SCREEN_W, SLOT_H));
    layer_set_update_proc(s_slot_layer[i], prv_slot_update);
    layer_add_child(root, s_slot_layer[i]);
    s_fill_layer[i] = layer_create(GRect(INNER_X, INNER_Y, 0, INNER_H));
    layer_set_update_proc(s_fill_layer[i], prv_fill_update);
    layer_add_child(s_slot_layer[i], s_fill_layer[i]);
    layer_set_hidden(s_slot_layer[i], true);
  }
  prv_layout_slots();
}

static void prv_main_unload(Window *window) {
  for (int i = 0; i < MAX_TIMERS; i++) {
    layer_destroy(s_fill_layer[i]);
    layer_destroy(s_slot_layer[i]);
  }
  layer_destroy(s_base_layer);
}

// --- shared menu chrome ----------------------------------------------------
#define HEADER_H 30

static void prv_draw_header_bar(GContext *ctx, const Layer *layer, const char *text) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, C_ACCENT);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_draw_text(ctx, text, s_font_g18b, GRect(0, b.origin.y + 3, b.size.w, 24),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
}

// --- presets window --------------------------------------------------------
static uint16_t prv_presets_num_rows(MenuLayer *ml, uint16_t sec, void *ctx) {
  return 1 + s_preset_count;
}

static int16_t prv_presets_cell_height(MenuLayer *ml, MenuIndex *idx, void *ctx) {
  return 50;  // ~4 rows visible under the header
}

// running/paused timer started from this preset, if any
static int prv_timer_with_dur(int dur) {
  for (int i = 0; i < MAX_TIMERS; i++)
    if (s_timers[i].used && !s_timers[i].done_at && s_timers[i].preset_dur == dur) return i;
  return -1;
}

static int16_t prv_presets_header_height(MenuLayer *ml, uint16_t sec, void *ctx) {
  return HEADER_H;
}

static void prv_presets_draw_header(GContext *ctx, const Layer *cell, uint16_t sec, void *d) {
  prv_draw_header_bar(ctx, cell, "START A TIMER");
}

static void prv_presets_draw_row(GContext *ctx, const Layer *cell, MenuIndex *idx, void *d) {
  GRect b = layer_get_bounds(cell);
  bool hl = menu_cell_layer_is_highlighted(cell);
  graphics_context_set_text_color(ctx, hl ? GColorBlack : GColorWhite);
  if (idx->row == 0) {
    graphics_draw_text(ctx, "+ New", s_font_g24b, GRect(10, b.origin.y + 10, b.size.w - 20, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  } else {
    int dur = s_presets[idx->row - 1].dur;
    int live = prv_timer_with_dur(dur);
    char buf[16];
    prv_fmt_dur(dur, buf, sizeof(buf));
    graphics_draw_text(ctx, buf, s_font_leco26, GRect(10, b.origin.y + 9, 110, 32),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    if (live >= 0) {
      // play/pause marker: this duration is already on the face
      Timer *t = &s_timers[live];
      GColor mc = hl ? GColorBlack : GColorFromHEX(TIMER_COLORS[t->color]);
      GSize sz = graphics_text_layout_get_content_size(buf, s_font_leco26,
          GRect(0, 0, 110, 32), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
      int mx = 10 + sz.w + 9, my = b.origin.y + 18;
      if (t->paused) {
        graphics_context_set_fill_color(ctx, mc);
        graphics_fill_rect(ctx, GRect(mx, my, 4, 14), 0, GCornerNone);
        graphics_fill_rect(ctx, GRect(mx + 6, my, 4, 14), 0, GCornerNone);
      } else {
        graphics_context_set_fill_color(ctx, mc);
        GPathInfo pi = {.num_points = 3,
                        .points = (GPoint[]){{mx, my}, {mx, my + 14}, {mx + 11, my + 7}}};
        GPath *p = gpath_create(&pi);
        gpath_draw_filled(ctx, p);
        gpath_destroy(p);
      }
    }
    if (hl) {  // finish time: live timer's actual ETA, else preview from now
      char eta[16], line[24];
      time_t at = live >= 0 ? prv_eta(&s_timers[live]) : time(NULL) + dur;
      prv_fmt_clock(at, eta, sizeof(eta), true);
      snprintf(line, sizeof(line), "\xE2\x86\x92 %s", eta);
      graphics_draw_text(ctx, line, s_font_g18b, GRect(b.size.w - 92, b.origin.y + 12, 85, 22),
                         GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
    }
  }
  // separator
  graphics_context_set_fill_color(ctx, GColorFromHEX(0x555555));
  graphics_fill_rect(ctx, GRect(0, b.origin.y + b.size.h - 1, b.size.w, 1), 0, GCornerNone);
}

static void prv_editor_open(const char *title, int seed, void (*cb)(int));

static void prv_new_timer_cb(int seconds) {
  // custom durations become presets themselves, so they stick around
  Preset *p = prv_preset_add(seconds);
  Preset tmp;
  if (!p) {  // preset table full: still run it as a one-off
    prv_preset_defaults(&tmp, seconds);
    p = &tmp;
  }
  if (prv_create_from_preset(p)) prv_pop_to_face();
}

static void prv_presets_up(ClickRecognizerRef ref, void *ctx) {
  menu_layer_set_selected_next(s_presets_menu, true, MenuRowAlignCenter, true);
}
static void prv_presets_down(ClickRecognizerRef ref, void *ctx) {
  menu_layer_set_selected_next(s_presets_menu, false, MenuRowAlignCenter, true);
}
static void prv_presets_select(ClickRecognizerRef ref, void *ctx) {
  MenuIndex idx = menu_layer_get_selected_index(s_presets_menu);
  if (idx.row == 0) {
    prv_editor_open("NEW TIMER", 300, prv_new_timer_cb);
  } else {
    Preset *p = &s_presets[idx.row - 1];
    int live = prv_timer_with_dur(p->dur);
    if (live >= 0) {
      // already on the face: jump to it instead of starting a duplicate
      s_sel = live;
      prv_layout_slots();
      prv_pop_to_face();
    } else if (prv_create_from_preset(p)) {
      prv_pop_to_face();
    }
  }
}
static void prv_presets_back(ClickRecognizerRef ref, void *ctx) {
  window_stack_pop(true);  // back to the face
}
static void prv_presets_click_config(void *ctx) {
  window_single_repeating_click_subscribe(BUTTON_ID_UP, 150, prv_presets_up);
  window_single_repeating_click_subscribe(BUTTON_ID_DOWN, 150, prv_presets_down);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_presets_select);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_presets_back);
}

static void prv_presets_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(root);
  s_presets_menu = menu_layer_create(bounds);
  menu_layer_set_callbacks(s_presets_menu, NULL, (MenuLayerCallbacks){
    .get_num_rows = prv_presets_num_rows,
    .get_cell_height = prv_presets_cell_height,
    .get_header_height = prv_presets_header_height,
    .draw_header = prv_presets_draw_header,
    .draw_row = prv_presets_draw_row,
  });
  menu_layer_set_normal_colors(s_presets_menu, GColorBlack, GColorWhite);
  menu_layer_set_highlight_colors(s_presets_menu, C_ORANGE, GColorBlack);
  menu_layer_set_selected_index(s_presets_menu, MenuIndex(0, 1), MenuRowAlignCenter, false);
  layer_add_child(root, menu_layer_get_layer(s_presets_menu));
  window_set_click_config_provider(window, prv_presets_click_config);
}

static void prv_presets_unload(Window *window) {
  menu_layer_destroy(s_presets_menu);
  s_presets_menu = NULL;
}

// --- action window (hold SELECT) -------------------------------------------
static const char *ACTION_ITEMS[] = {"Restart", "Alerts", "Edit length",
                                     "Remove from running", "Delete preset"};
#define NUM_ACTIONS 5

static void prv_action_update(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, GColorFromHEX(0x000055));
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  Timer *t = (s_action_timer >= 0) ? &s_timers[s_action_timer] : NULL;
  char dbuf[16] = "", hbuf[24];
  if (t) prv_fmt_dur(t->dur, dbuf, sizeof(dbuf));
  snprintf(hbuf, sizeof(hbuf), "%s TIMER", dbuf);

  graphics_context_set_fill_color(ctx, C_ACCENT);
  graphics_fill_rect(ctx, GRect(0, 0, b.size.w, HEADER_H), 0, GCornerNone);
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_draw_text(ctx, hbuf, s_font_g18b, GRect(0, 3, b.size.w, 24),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);

  // 4 rows visible at a time; the list scrolls to keep the selection on screen
  int row_h = 48;
  int first = s_action_sel > 3 ? s_action_sel - 3 : 0;
  for (int i = first; i < NUM_ACTIONS && i - first < 4; i++) {
    int top = HEADER_H + 4 + (i - first) * row_h;
    bool on = i == s_action_sel;
    if (on) {
      graphics_context_set_fill_color(ctx, GColorWhite);
      graphics_fill_rect(ctx, GRect(0, top, b.size.w, row_h), 0, GCornerNone);
    }
    // long labels drop to 18 bold so they fit the width
    GFont f = strlen(ACTION_ITEMS[i]) <= 12 ? s_font_g24b : s_font_g18b;
    graphics_context_set_text_color(ctx, on ? GColorBlack : GColorFromHEX(0xAAFFFF));
    graphics_draw_text(ctx, ACTION_ITEMS[i], f,
                       GRect(10, top + (f == s_font_g24b ? 9 : 12), b.size.w - (i <= 1 ? 80 : 18), 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    const char *right = "";
    char cbuf[8];
    if (i == 0) right = dbuf;
    if (i == 1 && t) {
      snprintf(cbuf, sizeof(cbuf), "%d", t->alert_count);
      right = cbuf;
    }
    graphics_draw_text(ctx, right, s_font_g24b, GRect(b.size.w - 80, top + 9, 70, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  }
}

static void prv_edit_length_cb(int seconds) {
  if (s_action_timer < 0) return;
  Timer *t = &s_timers[s_action_timer];
  if (seconds <= 0) return;
  int elapsed = t->dur - prv_remaining(t);
  if (elapsed < 0) elapsed = 0;
  t->dur = seconds;
  int remain = seconds - elapsed;
  if (remain < 0) remain = 0;
  if (t->paused) {
    t->remain_paused = remain;
  } else {
    t->ends_at = time(NULL) + remain;
    s_prev_remain[s_action_timer] = remain;
  }
  // drop absolute alerts that no longer fit; percent ones rescale for free
  int w = 0;
  for (int a = 0; a < t->alert_count; a++) {
    if (t->alerts[a].type == ALERT_ABS && t->alerts[a].value >= t->dur) continue;
    t->alerts[w++] = t->alerts[a];
  }
  t->alert_count = w;
  prv_sort_alerts(t);
  if (remain == 0) {
    t->done_at = time(NULL);
    t->dismissed = 0;
  }
  prv_save();
  prv_pop_to_face();
}

static void prv_action_select(ClickRecognizerRef ref, void *ctx) {
  if (s_action_timer < 0) return;
  Timer *t = &s_timers[s_action_timer];
  switch (s_action_sel) {
    case 0:  // Restart
      t->paused = 0;
      t->done_at = 0;
      t->dismissed = 0;
      t->ends_at = time(NULL) + t->dur;
      s_prev_remain[s_action_timer] = t->dur;
      prv_save();
      prv_pop_to_face();
      break;
    case 1:  // Alerts
      s_alerts_timer = s_action_timer;
      window_stack_push(s_alerts_window, true);
      break;
    case 2:  // Edit length
      prv_editor_open("TIMER LENGTH", t->dur, prv_edit_length_cb);
      break;
    case 3:  // Remove from running
      memset(t, 0, sizeof(*t));
      prv_save();
      prv_pop_to_face();
      break;
    case 4:  // Delete preset: confirm first
      window_stack_push(s_confirm_window, true);
      break;
  }
  prv_layout_slots();
}

static void prv_action_up(ClickRecognizerRef ref, void *ctx) {
  s_action_sel = (s_action_sel + NUM_ACTIONS - 1) % NUM_ACTIONS;
  layer_mark_dirty(s_action_layer);
}
static void prv_action_down(ClickRecognizerRef ref, void *ctx) {
  s_action_sel = (s_action_sel + 1) % NUM_ACTIONS;
  layer_mark_dirty(s_action_layer);
}
static void prv_action_back(ClickRecognizerRef ref, void *ctx) {
  window_stack_pop(true);
}
static void prv_action_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_UP, prv_action_up);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_action_down);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_action_select);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_action_back);
}

static void prv_action_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_action_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_action_layer, prv_action_update);
  layer_add_child(root, s_action_layer);
  window_set_click_config_provider(window, prv_action_click_config);
}
static void prv_action_unload(Window *window) {
  layer_destroy(s_action_layer);
}

// --- delete-preset confirmation --------------------------------------------
static void prv_confirm_update(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, b, 0, GCornerNone);

  graphics_context_set_fill_color(ctx, C_RED);
  graphics_fill_rect(ctx, GRect(0, 0, b.size.w, HEADER_H), 0, GCornerNone);
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_draw_text(ctx, "DELETE PRESET", s_font_g18b, GRect(0, 3, b.size.w, 24),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);

  char dbuf[16] = "";
  if (s_action_timer >= 0) prv_fmt_dur(s_timers[s_action_timer].dur, dbuf, sizeof(dbuf));
  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(ctx, dbuf, s_font_leco26, GRect(0, HEADER_H + 14, b.size.w, 32),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
  graphics_draw_text(ctx,
                     "This permanently removes\nthe preset and its alerts\nfrom the timer list.",
                     s_font_g18b, GRect(8, HEADER_H + 54, b.size.w - 16, 80),
                     GTextOverflowModeWordWrap, GTextAlignmentCenter, NULL);
  graphics_context_set_text_color(ctx, C_DIM);
  graphics_draw_text(ctx, "SELECT delete \xC2\xB7 BACK cancel", s_font_g14b,
                     GRect(0, b.size.h - 26, b.size.w, 18),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
}

static void prv_confirm_select(ClickRecognizerRef ref, void *ctx) {
  if (s_action_timer >= 0) {
    Timer *t = &s_timers[s_action_timer];
    prv_preset_delete(t->preset_dur);
    memset(t, 0, sizeof(*t));
    prv_save();
  }
  prv_pop_to_face();
  prv_layout_slots();
}

static void prv_confirm_back(ClickRecognizerRef ref, void *ctx) {
  window_stack_pop(true);  // back to the action menu
}

static void prv_confirm_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_confirm_select);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_confirm_back);
}

static void prv_confirm_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_confirm_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_confirm_layer, prv_confirm_update);
  layer_add_child(root, s_confirm_layer);
  window_set_click_config_provider(window, prv_confirm_click_config);
}

static void prv_confirm_unload(Window *window) {
  layer_destroy(s_confirm_layer);
}

// --- alerts window ---------------------------------------------------------
// rows: 0 = add · 1..n = alerts · n+1 = END · n+2 = 3-2-1 · n+3 = repeat
static uint16_t prv_alerts_num_rows(MenuLayer *ml, uint16_t sec, void *ctx) {
  Timer *t = &s_timers[s_alerts_timer];
  return 1 + t->alert_count + 3;
}
static int16_t prv_alerts_cell_height(MenuLayer *ml, MenuIndex *idx, void *ctx) {
  return 46;
}
static int16_t prv_alerts_header_height(MenuLayer *ml, uint16_t sec, void *ctx) {
  return HEADER_H;
}
static void prv_alerts_draw_header(GContext *ctx, const Layer *cell, uint16_t sec, void *d) {
  char dbuf[16], hbuf[28];
  prv_fmt_dur(s_timers[s_alerts_timer].dur, dbuf, sizeof(dbuf));
  snprintf(hbuf, sizeof(hbuf), "ALERTS \xC2\xB7 %s", dbuf);
  prv_draw_header_bar(ctx, cell, hbuf);
}

static void prv_alert_spec_str(const Timer *t, const Alert *a, char *spec, size_t slen,
                               char *resolved, size_t rlen) {
  if (a->type == ALERT_PCT) {
    snprintf(spec, slen, "%d%%", a->value);
    char d[16];
    prv_fmt_dur(prv_alert_resolved(t, a), d, sizeof(d));
    snprintf(resolved, rlen, "-%s", d);
  } else {
    char d[16];
    prv_fmt_dur(a->value, d, sizeof(d));
    snprintf(spec, slen, "-%s", d);
    resolved[0] = 0;
  }
}

static void prv_alerts_draw_row(GContext *ctx, const Layer *cell, MenuIndex *idx, void *d) {
  GRect b = layer_get_bounds(cell);
  bool hl = menu_cell_layer_is_highlighted(cell);
  Timer *t = &s_timers[s_alerts_timer];
  int n = t->alert_count;
  GColor fg = hl ? GColorBlack : GColorWhite;
  GColor dim = hl ? GColorBlack : C_DIM;
  graphics_context_set_text_color(ctx, fg);

  if (idx->row == 0) {
    graphics_draw_text(ctx, "+ Add alert", s_font_g24b, GRect(9, b.origin.y + 8, b.size.w - 18, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
  } else if ((int)idx->row <= n) {
    Alert *a = &t->alerts[idx->row - 1];
    char spec[20], res[20];
    prv_alert_spec_str(t, a, spec, sizeof(spec), res, sizeof(res));
    graphics_draw_text(ctx, spec, s_font_g24b, GRect(9, b.origin.y + 8, 90, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    if (res[0]) {
      GSize sz = graphics_text_layout_get_content_size(spec, s_font_g24b,
          GRect(0, 0, 90, 30), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
      graphics_context_set_text_color(ctx, dim);
      graphics_draw_text(ctx, res, s_font_g18b, GRect(9 + sz.w + 7, b.origin.y + 13, 80, 22),
                         GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    }
    graphics_context_set_text_color(ctx, hl ? GColorBlack : C_DIM);
    graphics_draw_text(ctx, PATTERN_NAMES[a->pattern], s_font_g18b,
                       GRect(b.size.w - 82, b.origin.y + 13, 75, 22),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  } else if ((int)idx->row == n + 1) {
    graphics_draw_text(ctx, "3\xC2\xB7" "2\xC2\xB7" "1", s_font_g24b,
                       GRect(9, b.origin.y + 8, 110, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    graphics_context_set_text_color(ctx, fg);
    graphics_draw_text(ctx, t->countdown ? "ON" : "OFF", s_font_g24b,
                       GRect(b.size.w - 67, b.origin.y + 8, 60, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  } else if ((int)idx->row == n + 2) {
    graphics_draw_text(ctx, "END", s_font_g24b, GRect(9, b.origin.y + 8, 90, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    graphics_context_set_text_color(ctx, hl ? GColorBlack : C_DIM);
    graphics_draw_text(ctx, t->end_silent ? "silent" : "long x3", s_font_g18b,
                       GRect(b.size.w - 92, b.origin.y + 13, 85, 22),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  } else {
    graphics_context_set_text_color(ctx, hl ? GColorBlack : C_DIM);
    graphics_draw_text(ctx, "repeat until\ndismissed", s_font_g14b,
                       GRect(9, b.origin.y + 4, b.size.w - 70, 40),
                       GTextOverflowModeWordWrap, GTextAlignmentLeft, NULL);
    graphics_context_set_text_color(ctx, fg);
    graphics_draw_text(ctx, t->repeat ? "ON" : "OFF", s_font_g24b,
                       GRect(b.size.w - 67, b.origin.y + 8, 60, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  }
  graphics_context_set_fill_color(ctx, GColorFromHEX(0x555555));
  graphics_fill_rect(ctx, GRect(0, b.origin.y + b.size.h - 1, b.size.w, 1), 0, GCornerNone);
}

static void prv_aedit_open(int alert_idx);

static void prv_alerts_up(ClickRecognizerRef ref, void *ctx) {
  menu_layer_set_selected_next(s_alerts_menu, true, MenuRowAlignCenter, true);
}
static void prv_alerts_down(ClickRecognizerRef ref, void *ctx) {
  menu_layer_set_selected_next(s_alerts_menu, false, MenuRowAlignCenter, true);
}
static void prv_alerts_select(ClickRecognizerRef ref, void *ctx) {
  Timer *t = &s_timers[s_alerts_timer];
  MenuIndex idx = menu_layer_get_selected_index(s_alerts_menu);
  int n = t->alert_count;
  if (idx.row == 0) {
    if (n >= MAX_ALERTS) {
      vibes_short_pulse();
      return;
    }
    Alert a = {.type = ALERT_ABS, .pattern = PAT_SHORT, .value = 60};
    if (t->dur <= 60) a = (Alert){.type = ALERT_PCT, .pattern = PAT_SHORT, .value = 50};
    t->alerts[n] = a;
    t->alert_count = n + 1;
    prv_sort_alerts(t);
    prv_save();
    prv_sync_profile(t);
    menu_layer_reload_data(s_alerts_menu);
    // find it after the sort and open the editor
    for (int i = 0; i < t->alert_count; i++)
      if (memcmp(&t->alerts[i], &a, sizeof(a)) == 0) { prv_aedit_open(i); break; }
  } else if ((int)idx.row <= n) {
    prv_aedit_open(idx.row - 1);
  } else if ((int)idx.row == n + 1) {
    t->countdown = !t->countdown;
    prv_save();
    prv_sync_profile(t);
    layer_mark_dirty(menu_layer_get_layer(s_alerts_menu));
  } else if ((int)idx.row == n + 2) {
    t->end_silent = !t->end_silent;
    prv_save();
    prv_sync_profile(t);
    layer_mark_dirty(menu_layer_get_layer(s_alerts_menu));
  } else {
    t->repeat = !t->repeat;
    prv_save();
    prv_sync_profile(t);
    layer_mark_dirty(menu_layer_get_layer(s_alerts_menu));
  }
}
static void prv_alerts_back(ClickRecognizerRef ref, void *ctx) {
  window_stack_pop(true);
}
static void prv_alerts_click_config(void *ctx) {
  window_single_repeating_click_subscribe(BUTTON_ID_UP, 150, prv_alerts_up);
  window_single_repeating_click_subscribe(BUTTON_ID_DOWN, 150, prv_alerts_down);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_alerts_select);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_alerts_back);
}

static void prv_alerts_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_alerts_menu = menu_layer_create(layer_get_bounds(root));
  menu_layer_set_callbacks(s_alerts_menu, NULL, (MenuLayerCallbacks){
    .get_num_rows = prv_alerts_num_rows,
    .get_cell_height = prv_alerts_cell_height,
    .get_header_height = prv_alerts_header_height,
    .draw_header = prv_alerts_draw_header,
    .draw_row = prv_alerts_draw_row,
  });
  menu_layer_set_normal_colors(s_alerts_menu, GColorBlack, GColorWhite);
  menu_layer_set_highlight_colors(s_alerts_menu, C_ORANGE, GColorBlack);
  layer_add_child(root, menu_layer_get_layer(s_alerts_menu));
  window_set_click_config_provider(window, prv_alerts_click_config);
}
static void prv_alerts_unload(Window *window) {
  menu_layer_destroy(s_alerts_menu);
  s_alerts_menu = NULL;
}

// --- alert editor ----------------------------------------------------------
static const char *AEDIT_ITEMS[] = {"Type", "Value", "Pattern", "Delete"};
#define NUM_AEDIT 4
static const uint16_t PCT_STEPS[] = {10, 25, 50, 75, 90};

static Alert *prv_aedit_alert(void) {
  if (s_alerts_timer < 0 || s_aedit_idx < 0) return NULL;
  Timer *t = &s_timers[s_alerts_timer];
  if (s_aedit_idx >= t->alert_count) return NULL;
  return &t->alerts[s_aedit_idx];
}

static void prv_aedit_update(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, b, 0, GCornerNone);
  Alert *a = prv_aedit_alert();
  if (!a) return;
  Timer *t = &s_timers[s_alerts_timer];

  char spec[20], res[20], hbuf[32];
  prv_alert_spec_str(t, a, spec, sizeof(spec), res, sizeof(res));
  snprintf(hbuf, sizeof(hbuf), "ALERT %s", spec);
  graphics_context_set_fill_color(ctx, C_ACCENT);
  graphics_fill_rect(ctx, GRect(0, 0, b.size.w, HEADER_H), 0, GCornerNone);
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_draw_text(ctx, hbuf, s_font_g14b, GRect(0, 1, b.size.w, 18),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);

  for (int i = 0; i < NUM_AEDIT; i++) {
    int top = HEADER_H + 8 + i * 46;
    bool on = i == s_aedit_sel;
    if (on) {
      graphics_context_set_fill_color(ctx, C_ORANGE);
      graphics_fill_rect(ctx, GRect(0, top, b.size.w, 46), 0, GCornerNone);
    }
    graphics_context_set_text_color(ctx, on ? GColorBlack : GColorWhite);
    graphics_draw_text(ctx, AEDIT_ITEMS[i], s_font_g24b, GRect(10, top + 8, 100, 30),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    char rbuf[20] = "";
    if (i == 0) snprintf(rbuf, sizeof(rbuf), a->type == ALERT_PCT ? "percent" : "absolute");
    if (i == 1) snprintf(rbuf, sizeof(rbuf), "%s", spec);
    if (i == 2) snprintf(rbuf, sizeof(rbuf), "%s", PATTERN_NAMES[a->pattern]);
    graphics_draw_text(ctx, rbuf, s_font_g18b, GRect(b.size.w - 100, top + 12, 90, 24),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentRight, NULL);
  }
}

static void prv_aedit_value_cb(int seconds) {
  Alert *a = prv_aedit_alert();
  if (!a) return;
  Timer *t = &s_timers[s_alerts_timer];
  if (seconds >= t->dur) seconds = t->dur - 1;
  if (seconds < 1) seconds = 1;
  a->value = seconds;
  prv_sort_alerts(t);
  prv_save();
  prv_sync_profile(t);
  layer_mark_dirty(s_aedit_layer);
}

static void prv_aedit_select(ClickRecognizerRef ref, void *ctx) {
  Alert *a = prv_aedit_alert();
  if (!a) return;
  Timer *t = &s_timers[s_alerts_timer];
  switch (s_aedit_sel) {
    case 0:
      if (a->type == ALERT_PCT) {
        a->type = ALERT_ABS;
        a->value = 60 < t->dur ? 60 : t->dur / 2;
      } else {
        a->type = ALERT_PCT;
        a->value = 50;
      }
      break;
    case 1:
      if (a->type == ALERT_PCT) {
        unsigned i = 0;
        while (i < ARRAY_LENGTH(PCT_STEPS) && PCT_STEPS[i] != a->value) i++;
        a->value = PCT_STEPS[(i + 1) % ARRAY_LENGTH(PCT_STEPS)];
      } else {
        prv_editor_open("ALERT AT", a->value, prv_aedit_value_cb);
        return;
      }
      break;
    case 2:
      a->pattern = (a->pattern + 1) % PAT_COUNT;
      prv_vibe(a->pattern);  // preview
      break;
    case 3: {
      for (int i = s_aedit_idx; i < t->alert_count - 1; i++)
        t->alerts[i] = t->alerts[i + 1];
      t->alert_count--;
      prv_save();
      prv_sync_profile(t);
      window_stack_pop(true);
      return;
    }
  }
  prv_sort_alerts(t);
  prv_save();
  prv_sync_profile(t);
  layer_mark_dirty(s_aedit_layer);
}

static void prv_aedit_up(ClickRecognizerRef ref, void *ctx) {
  s_aedit_sel = (s_aedit_sel + NUM_AEDIT - 1) % NUM_AEDIT;
  layer_mark_dirty(s_aedit_layer);
}
static void prv_aedit_down(ClickRecognizerRef ref, void *ctx) {
  s_aedit_sel = (s_aedit_sel + 1) % NUM_AEDIT;
  layer_mark_dirty(s_aedit_layer);
}
static void prv_aedit_back(ClickRecognizerRef ref, void *ctx) {
  window_stack_pop(true);
}
static void prv_aedit_click_config(void *ctx) {
  window_single_click_subscribe(BUTTON_ID_UP, prv_aedit_up);
  window_single_click_subscribe(BUTTON_ID_DOWN, prv_aedit_down);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_aedit_select);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_aedit_back);
}
static void prv_aedit_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_aedit_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_aedit_layer, prv_aedit_update);
  layer_add_child(root, s_aedit_layer);
  window_set_click_config_provider(window, prv_aedit_click_config);
}
static void prv_aedit_unload(Window *window) {
  layer_destroy(s_aedit_layer);
  // the alert may have been re-sorted; refresh the list beneath
  if (s_alerts_menu) menu_layer_reload_data(s_alerts_menu);
}
static void prv_aedit_open(int alert_idx) {
  s_aedit_idx = alert_idx;
  s_aedit_sel = 0;
  window_stack_push(s_aedit_window, true);
}

// --- duration editor (H:MM:SS picker) --------------------------------------
static void prv_editor_update(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, b, 0, GCornerNone);

  graphics_context_set_fill_color(ctx, C_ACCENT);
  graphics_fill_rect(ctx, GRect(0, 0, b.size.w, HEADER_H), 0, GCornerNone);
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_draw_text(ctx, s_ed_title, s_font_g14b, GRect(0, 1, b.size.w, 18),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);

  char parts[3][4];
  snprintf(parts[0], 4, "%d", s_ed_h);
  snprintf(parts[1], 4, "%02d", s_ed_m);
  snprintf(parts[2], 4, "%02d", s_ed_s);
  int y = 88;
  // measure widths: field, colon
  GSize colon = graphics_text_layout_get_content_size(":", s_font_leco36,
      GRect(0, 0, 40, 44), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
  GSize w[3];
  int total = 0;
  for (int i = 0; i < 3; i++) {
    w[i] = graphics_text_layout_get_content_size(parts[i], s_font_leco36,
        GRect(0, 0, 120, 44), GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft);
    total += w[i].w;
  }
  total += 2 * colon.w + 4 * 3;
  int x = (b.size.w - total) / 2;
  for (int i = 0; i < 3; i++) {
    GColor fg = (i == s_ed_field) ? C_ORANGE : GColorWhite;
    graphics_context_set_text_color(ctx, fg);
    graphics_draw_text(ctx, parts[i], s_font_leco36, GRect(x, y, w[i].w + 4, 44),
                       GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
    if (i == s_ed_field) {
      graphics_context_set_fill_color(ctx, C_ORANGE);
      graphics_fill_rect(ctx, GRect(x, y + 46, w[i].w, 3), 0, GCornerNone);
    }
    x += w[i].w + 3;
    if (i < 2) {
      graphics_context_set_text_color(ctx, GColorWhite);
      graphics_draw_text(ctx, ":", s_font_leco36, GRect(x, y, colon.w + 4, 44),
                         GTextOverflowModeTrailingEllipsis, GTextAlignmentLeft, NULL);
      x += colon.w + 3;
    }
  }
  graphics_context_set_text_color(ctx, C_DIM);
  graphics_draw_text(ctx, "UP/DOWN adjust \xC2\xB7 SELECT next",
                     s_font_g14, GRect(0, b.size.h - 40, b.size.w, 18),
                     GTextOverflowModeTrailingEllipsis, GTextAlignmentCenter, NULL);
}

static void prv_editor_adjust(int delta) {
  int *f = s_ed_field == 0 ? &s_ed_h : s_ed_field == 1 ? &s_ed_m : &s_ed_s;
  int mod = s_ed_field == 0 ? 10 : 60;
  *f = (*f + delta + mod) % mod;
  layer_mark_dirty(s_editor_layer);
}
static void prv_editor_up(ClickRecognizerRef ref, void *ctx) { prv_editor_adjust(1); }
static void prv_editor_down(ClickRecognizerRef ref, void *ctx) { prv_editor_adjust(-1); }
static void prv_editor_select(ClickRecognizerRef ref, void *ctx) {
  if (s_ed_field < 2) {
    s_ed_field++;
    layer_mark_dirty(s_editor_layer);
    return;
  }
  int total = s_ed_h * 3600 + s_ed_m * 60 + s_ed_s;
  void (*cb)(int) = s_ed_cb;
  window_stack_pop(true);
  if (total > 0 && cb) cb(total);
}
static void prv_editor_back(ClickRecognizerRef ref, void *ctx) {
  if (s_ed_field > 0) {
    s_ed_field--;
    layer_mark_dirty(s_editor_layer);
    return;
  }
  window_stack_pop(true);
}
static void prv_editor_click_config(void *ctx) {
  window_single_repeating_click_subscribe(BUTTON_ID_UP, 120, prv_editor_up);
  window_single_repeating_click_subscribe(BUTTON_ID_DOWN, 120, prv_editor_down);
  window_single_click_subscribe(BUTTON_ID_SELECT, prv_editor_select);
  window_single_click_subscribe(BUTTON_ID_BACK, prv_editor_back);
}
static void prv_editor_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_editor_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_editor_layer, prv_editor_update);
  layer_add_child(root, s_editor_layer);
  window_set_click_config_provider(window, prv_editor_click_config);
}
static void prv_editor_unload(Window *window) {
  layer_destroy(s_editor_layer);
}
static void prv_editor_open(const char *title, int seed, void (*cb)(int)) {
  if (seed < 0) seed = 0;
  if (seed > MAX_DUR) seed = MAX_DUR;
  s_ed_title = title;
  s_ed_cb = cb;
  s_ed_h = seed / 3600;
  s_ed_m = (seed % 3600) / 60;
  s_ed_s = seed % 60;
  s_ed_field = s_ed_h ? 0 : 1;
  window_stack_push(s_editor_window, true);
}

// --- weather ---------------------------------------------------------------
static void prv_inbox_received(DictionaryIterator *iter, void *context) {
  Tuple *tp;
  bool got = false;
  if ((tp = dict_find(iter, MESSAGE_KEY_WeatherTemp))) { s_wx_temp = tp->value->int32; got = true; }
  if ((tp = dict_find(iter, MESSAGE_KEY_WeatherHi))) s_wx_hi = tp->value->int32;
  if ((tp = dict_find(iter, MESSAGE_KEY_WeatherLo))) s_wx_lo = tp->value->int32;
  if ((tp = dict_find(iter, MESSAGE_KEY_WeatherIcon))) s_wx_icon = tp->value->int32;
  if (got) {
    WxStore wx = {.temp = s_wx_temp, .hi = s_wx_hi, .lo = s_wx_lo, .icon = s_wx_icon};
    persist_write_data(KEY_WEATHER, &wx, sizeof(wx));
    if (s_base_layer) layer_mark_dirty(s_base_layer);
  }
}

// --- init ------------------------------------------------------------------
static void prv_restore_state(void) {
  time_t now = time(NULL);
  for (int i = 0; i < MAX_TIMERS; i++) {
    Timer *t = &s_timers[i];
    if (!t->used) continue;
    if (t->paused && t->remain_paused <= 0) {  // nothing left to resume
      memset(t, 0, sizeof(*t));
      continue;
    }
    if (!t->paused && !t->done_at && t->ends_at <= now) {
      // ended while we were closed
      t->done_at = t->ends_at;
      t->dismissed = 0;
    }
    if (t->done_at && now - t->done_at >= DONE_HOLD_S) {
      memset(t, 0, sizeof(*t));
      continue;
    }
    s_prev_remain[i] = prv_remaining(t);
  }
}

static void prv_handle_wakeup_launch(void) {
  if (launch_reason() != APP_LAUNCH_WAKEUP) return;
  uint8_t pat, kind;
  int ti;
  time_t evt = prv_next_event(&pat, &ti, &kind);
  time_t now = time(NULL);
  if (!evt || ti < 0 || evt - now > 90) return;
  s_sel = prv_pos_of(ti);
  s_banner_active = true;
  s_banner_time = evt;
  s_banner_pattern = pat;
  s_banner_kind = kind;
  s_banner_timer = ti;
  // repeating end vibes resume for timers that just finished
  for (int i = 0; i < MAX_TIMERS; i++) {
    Timer *t = &s_timers[i];
    if (t->used && t->done_at && t->repeat && !t->dismissed) {
      prv_vibe(PAT_END);
      prv_schedule_repeat_vibe();
    }
  }
}

static void prv_init(void) {
  s_font_g14 = fonts_get_system_font(FONT_KEY_GOTHIC_14);
  s_font_g14b = fonts_get_system_font(FONT_KEY_GOTHIC_14_BOLD);
  s_font_g18b = fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD);
  s_font_g24b = fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD);
  s_font_g28b = fonts_get_system_font(FONT_KEY_GOTHIC_28_BOLD);
  s_font_leco20 = fonts_get_system_font(FONT_KEY_LECO_20_BOLD_NUMBERS);
  s_font_leco26 = fonts_get_system_font(FONT_KEY_LECO_26_BOLD_NUMBERS_AM_PM);
  s_font_leco32 = fonts_get_system_font(FONT_KEY_LECO_32_BOLD_NUMBERS);
  s_font_leco36 = fonts_get_system_font(FONT_KEY_LECO_36_BOLD_NUMBERS);
  s_font_leco42 = fonts_get_system_font(FONT_KEY_LECO_42_NUMBERS);

  prv_load();
  wakeup_cancel_all();
  prv_restore_state();

  s_main_window = window_create();
  window_set_background_color(s_main_window, GColorBlack);
  window_set_window_handlers(s_main_window, (WindowHandlers){
    .load = prv_main_load, .unload = prv_main_unload});
  window_set_click_config_provider(s_main_window, prv_face_click_config);

  s_presets_window = window_create();
  window_set_background_color(s_presets_window, GColorBlack);
  window_set_window_handlers(s_presets_window, (WindowHandlers){
    .load = prv_presets_load, .unload = prv_presets_unload});

  s_action_window = window_create();
  window_set_background_color(s_action_window, GColorFromHEX(0x000055));
  window_set_window_handlers(s_action_window, (WindowHandlers){
    .load = prv_action_load, .unload = prv_action_unload});

  s_alerts_window = window_create();
  window_set_background_color(s_alerts_window, GColorBlack);
  window_set_window_handlers(s_alerts_window, (WindowHandlers){
    .load = prv_alerts_load, .unload = prv_alerts_unload});

  s_confirm_window = window_create();
  window_set_background_color(s_confirm_window, GColorBlack);
  window_set_window_handlers(s_confirm_window, (WindowHandlers){
    .load = prv_confirm_load, .unload = prv_confirm_unload});

  s_aedit_window = window_create();
  window_set_background_color(s_aedit_window, GColorBlack);
  window_set_window_handlers(s_aedit_window, (WindowHandlers){
    .load = prv_aedit_load, .unload = prv_aedit_unload});

  s_editor_window = window_create();
  window_set_background_color(s_editor_window, GColorBlack);
  window_set_window_handlers(s_editor_window, (WindowHandlers){
    .load = prv_editor_load, .unload = prv_editor_unload});

  prv_handle_wakeup_launch();

  window_stack_push(s_main_window, false);

  tick_timer_service_subscribe(SECOND_UNIT, prv_tick);
  s_blink_timer = app_timer_register(500, prv_blink_cb, NULL);

  app_message_register_inbox_received(prv_inbox_received);
  app_message_open(256, 64);
}

static void prv_deinit(void) {
  prv_save();
  prv_schedule_wakeup();
  tick_timer_service_unsubscribe();
  if (s_blink_timer) app_timer_cancel(s_blink_timer);
  if (s_repeat_timer) app_timer_cancel(s_repeat_timer);
  window_destroy(s_editor_window);
  window_destroy(s_aedit_window);
  window_destroy(s_confirm_window);
  window_destroy(s_alerts_window);
  window_destroy(s_action_window);
  window_destroy(s_presets_window);
  window_destroy(s_main_window);
}

int main(void) {
  prv_init();
  app_event_loop();
  prv_deinit();
  return 0;
}
