// skope.c
//
// Audio oscilloscope for the skred scope-ipc shared memory ring buffer.
// Built on raylib. Three view modes:
//
//   STACKED    — one horizontal band per stereo pair. L and R waveforms
//                share the band; the region between them is filled with a
//                translucent tint showing stereo width. A thin correlation
//                meter sits on the right edge of each band.
//
//   OVERLAY    — all enabled pairs share one plot area. L drawn solid,
//                R drawn at 60% alpha; between-fill shows stereo spread.
//
//   LISSAJOUS  — X-Y phase plot per pair (L=X, R=Y). Classic phase-scope
//                view; great for checking mono compatibility, stereo
//                imaging, and mid-side balance.
//
// Channel layout from synth-types.h (RECORD_CHANNELS = 10):
//   ch 0,1  = Main bus (L/R)   — master stereo output
//   ch 2,3  = Track 1 (L/R)
//   ch 4,5  = Track 2 (L/R)
//   ch 6,7  = Track 3 (L/R)
//   ch 8,9  = Track 4 (L/R)
//
// CPU / refresh: the loop polls write_frame in shared memory; if it has
// not advanced, the loop sleeps and skips drawing. CPU use drops to ~0
// when skred is idle or skope is paused.

#if !defined(_WIN32) && !defined(_WIN64)
#  define _POSIX_C_SOURCE 200809L
#endif

#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <pthread.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include "raylib.h"
#ifdef SKOPE_HAVE_MINIAUDIO
#include "miniaudio.h"
#endif
#ifndef SKOPE_USE_EXTERNAL_SCOPE_IPC
#define SK_SCOPE_IPC_IMPLEMENTATION
#endif
#include <scope-ipc.h>
#include "vendor/sk_dsp/sk_dsp.h"
#include "atari_vector_font.h"
#include "hd44780_font.h"

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

#define SKOPE_NUM_PAIRS       5           // RECORD_CHANNELS / 2
#define SKOPE_CAPTURE_FRAMES  8192
#define SKOPE_TRACE_HISTORY   4           // phosphor layers
#define SKOPE_RECONNECT_S     1.0

// Render rate limits.
// We drive the loop ourselves rather than using SetTargetFPS so that we
// only draw when something actually changed.
//
// MAX_RENDER_HZ: fastest we'll redraw even if audio is flooding in.
//   44100 / 128 frames-per-block = ~344 blocks/sec. Capping at 30fps means
//   we draw ~1 in every 11 blocks — plenty for a scope display.
//
// POLL_INTERVAL_S: how long to sleep between write_frame checks when idle.
//   5ms gives ~200 checks/sec — fast enough to notice audio starting within
//   one block, cheap enough to barely register on a CPU usage meter.
//
// BLINK_INTERVAL_S: minimum redraw interval even when nothing changed,
//   so blinking indicators (HOLD, etc.) stay alive.
#define SKOPE_MAX_RENDER_HZ   30.0
#define SKOPE_MIN_FRAME_S     (1.0 / SKOPE_MAX_RENDER_HZ)  // ~33ms
#define SKOPE_POLL_INTERVAL_S 0.005   // 5ms between idle write_frame checks
#define SKOPE_BLINK_INTERVAL_S 0.1    // force redraw at 10Hz for blink

static const char *kDefaultName = SKRED_SCOPE_DEFAULT_NAME;

// Pair names shown in the UI
static const char *kDefaultPairName[SKOPE_NUM_PAIRS] = { "Main", "Tr1", "Tr2", "Tr3", "Tr4" };

// ---------------------------------------------------------------------------
// Theme — dark (phosphor) and light (paper/daylight) modes
// Toggle with L key.
// ---------------------------------------------------------------------------

typedef struct {
  Color crt_bg;          // CRT face background
  Color bezel;           // outer bezel / window background
  Color bezel_inner;     // inside of softkey buttons etc
  Color hud_bg;          // HUD panel background
  Color hud_sep;         // HUD separator line
  Color btn_outline;     // inactive softkey border
  Color btn_active;      // active softkey border + bright text
  Color grid_minor;      // minor graticule lines
  Color grid_major;      // major graticule lines (center axes)
  Color grid_tick;       // subdivision ticks on centre cross
  Color p31_bright;      // primary readout / trace bright
  Color p31_mid;         // secondary readout
  Color p31_dim;         // dim readout / labels
  Color amber;           // trigger / warning
  Color amber_dim;       // dimmed warning
  Color disconnected;    // disconnected status text
} skope_theme_t;

// Dark theme — classic P31 phosphor green on near-black CRT
static const skope_theme_t kThemeDark = {
  .crt_bg       = { 8,   13,  10,  255},
  .bezel        = {28,   30,  27,  255},
  .bezel_inner  = {16,   18,  15,  255},
  .hud_bg       = {20,   22,  19,  255},
  .hud_sep      = {55,   60,  50,  255},
  .btn_outline  = {70,   80,  65,  255},
  .btn_active   = {57,  255, 120,  255},
  .grid_minor   = {200, 210, 200,   28},
  .grid_major   = {220, 230, 220,   52},
  .grid_tick    = {220, 230, 220,   80},
  .p31_bright   = { 57, 255, 120,  255},
  .p31_mid      = { 32, 180,  75,  255},
  .p31_dim      = { 18, 100,  45,  255},
  .amber        = {255, 190,  40,  255},
  .amber_dim    = {170, 110,  18,  255},
  .disconnected = {200, 100,  55,  255},
};

// Light theme — dark ink on warm off-white, like a Tek screengrab or
// a scope with the graticule filter out. Traces stay vivid (same colors).
static const skope_theme_t kThemeLight = {
  .crt_bg       = {232, 235, 224,  255},  // warm off-white screen
  .bezel        = {155, 160, 148,  255},  // medium grey bezel
  .bezel_inner  = {175, 180, 168,  255},
  .hud_bg       = {165, 170, 158,  255},
  .hud_sep      = { 90,  95,  82,  255},
  .btn_outline  = { 70,  78,  62,  255},
  .btn_active   = { 20,  80,  35,  255},  // dark green active state
  .grid_minor   = {  0,   0,   0,   35},  // dark ink at low alpha
  .grid_major   = {  0,   0,   0,   70},
  .grid_tick    = {  0,   0,   0,  100},
  .p31_bright   = { 12,  60,  22,  255},  // dark forest green (readable on paper)
  .p31_mid      = { 30,  85,  45,  255},
  .p31_dim      = { 55, 110,  70,  255},
  .amber        = {140,  65,   0,  255},  // dark amber/brown
  .amber_dim    = {110,  50,   0,  255},
  .disconnected = {140,  40,  20,  255},
};

// Global font state — initialised in skope_init_display(), used everywhere.
static Font   g_hd_font;
static int    g_hd_cell_w;   // pixel width of one character cell (at chosen scale)
static int    g_hd_cell_h;   // pixel height of one character cell
typedef enum {
  TEXT_LCD = 0,
  TEXT_ATARI,
  TEXT_COUNT
} text_mode_t;

static text_mode_t g_text_mode; // mirrors s->text_mode; synced once per frame
                                // in skope_draw so tek_text/tek_measure (which
                                // don't take skope_t*) can see the current mode

// ---------------------------------------------------------------------------
// Enums
// ---------------------------------------------------------------------------

typedef enum {
  VIZ_TIME = 0,
  VIZ_XY,
  VIZ_XY_ROT,
  VIZ_FFT,
  VIZ_COUNT
} pair_viz_mode_t;

typedef enum {
  VIEW_STACKED = 0,   // one band per pair, L/R with stereo fill
  VIEW_OVERLAY,       // all pairs on one grid
  VIEW_GRID,          // side-by-side/top-to-bottom squares
  VIEW_COUNT
} view_mode_t;

typedef enum {
  TRIG_AUTO = 0,
  TRIG_NORMAL,
  TRIG_SINGLE,
  TRIG_EVENT,
  TRIG_COUNT
} trig_mode_t;

typedef enum {
  MATH_OFF = 0,
  MATH_SUB,
  MATH_ADD,
  MATH_MS,
  MATH_COUNT
} math_mode_t;

typedef enum {
  EDGE_RISING = 0,
  EDGE_FALLING,
  EDGE_COUNT
} trig_edge_t;

// ---------------------------------------------------------------------------
// Per-pair state
// ---------------------------------------------------------------------------

typedef struct {
  int     enabled;
  float   volts_per_div;   // amplitude scale factor (normalised float units per division)
  float   offset_div;      // vertical centre offset in divisions
  int     ac_coupled;      // 1 = subtract trace DC mean
  pair_viz_mode_t viz_mode;
} pair_state_t;

// ---------------------------------------------------------------------------
// Trace (one snapshot from the ring)
// ---------------------------------------------------------------------------

typedef struct {
  float   *samples;        // [frame * RECORD_CHANNELS + ch]
  int      frame_count;
  uint64_t first_frame;
  double   captured_at;
  int      valid;
  float    trig_fract;     // Fractional sample offset for anti-ghosting alignment
  int      trig_idx;       // Index of trigger within this trace's samples
} trace_t;

// ---------------------------------------------------------------------------
// App state
// ---------------------------------------------------------------------------

#define SKOPE_MAX_SOURCES 4

typedef enum {
  SRC_SHM = 0,
  SRC_STDIN,
  SRC_UDP,
  SRC_AUDIO
} skope_src_kind_t;

typedef struct {
  skred_scope_reader_t reader;
  skope_src_kind_t kind;
  int     connected;
  char    name[SKRED_SCOPE_NAME_MAX];
  int     filter_pair;          // -1 = all active pairs, 0..4 = specific pair
  double  last_connect_attempt;
  uint64_t last_write_frame;
  uint64_t last_generation;
  uint64_t last_event_sequence;
  uint64_t pending_event_frame;
  int      has_pending_event;
  float  *scratch;

  // Local non-SHM source state (stdin / udp / live audio)
  float  *local_ring;
  uint32_t local_cap;
  uint32_t local_rate;
  int     local_ch;
  int     udp_port;
#if defined(_WIN32)
  SOCKET  udp_sock;
  HANDLE  stdin_thread;
#else
  int     udp_sock;
  pthread_t stdin_thread;
#endif
  int     stdin_thread_active;
  volatile int local_stop;
  skred_scope_header_t local_hdr;
#ifdef SKOPE_HAVE_MINIAUDIO
  ma_device audio_dev;
  int     audio_started;
#endif
} skope_source_t;

typedef struct {
  // connections
  skope_source_t sources[SKOPE_MAX_SOURCES];
  int     num_sources;
  int     slot_source[SKOPE_NUM_PAIRS];
  int     slot_pair[SKOPE_NUM_PAIRS];
  char    slot_label[SKOPE_NUM_PAIRS][48];
  int     connected;            // 1 if any source is connected
  char    name[SKRED_SCOPE_NAME_MAX];
  char    status_text[SKRED_SCOPE_EVENT_TEXT_MAX];

  // buffers
  trace_t history[SKOPE_TRACE_HISTORY];
  int     history_head;
  int     history_count;
  uint32_t sample_capacity;
  uint64_t view_offset_frames; // 0 = newest window; positive = scrolled older
  int     view_dirty;

  // pairs
  pair_state_t pairs[SKOPE_NUM_PAIRS];
  int          selected_pair;   // which pair [ ] / scale / position acts on

  // trigger (operates on the L channel of the selected pair or independently)
  trig_mode_t  trig_mode;
  trig_edge_t  trig_edge;
  int          trig_pair;       // which pair is the trigger source
  int          trig_independent;// 0 = linked to trig_pair, 1 = per-band/per-source
  float        trig_level;
  float        trig_holdoff_s;
  double       last_trig_time;
  int          armed;

  // view
  view_mode_t  view_mode;
  int          persistence;
  float        persist_s;
  float        time_per_div_s;
  int          show_grid;
  int          show_hud;
  int          show_help;
  int          show_meas;
  int          show_cursors;
  float        cur_x[2];
  float        cur_y[2];
  int          drag_cursor;
  int          shot_counter;
  int          export_counter;
  math_mode_t  math_mode;
  Rectangle    last_crt;
  int          paused;
  int          dark_mode;       // 1 = dark (phosphor), 0 = light (paper)
  const skope_theme_t *theme;  // pointer into kThemeDark or kThemeLight
  text_mode_t  text_mode;      // LCD bitmap or Atari vector-style stroke text

  // window
  int    base_width, base_height;
  float  dpi_x, dpi_y;

  // render timing — we drive the loop ourselves, no SetTargetFPS
  double last_render_time;  // when we last called BeginDrawing
  int    needs_redraw;      // set by input handler or new data
} skope_t;

// ---------------------------------------------------------------------------
// Tektronix-style color palette — accessed via s->theme pointer
//
// All draw code uses TH(s, field) to look up the current theme color.
// This makes light/dark switching a single pointer swap with no other
// changes needed in drawing code.
// ---------------------------------------------------------------------------

#define TH(s, field)   ((s)->theme->field)

// Per-pair trace colors: same in both themes (the waveforms stay vivid).
// L channel = full color, R = dimmed version (see pair_color_r).
static const Color kPairColor[SKOPE_NUM_PAIRS] = {
  { 57, 255, 120, 255},   // Main — P31 green
  {255, 200,  50, 255},   // Tr1  — amber
  { 80, 210, 255, 255},   // Tr2  — cyan
  {255, 100, 170, 255},   // Tr3  — pink
  {180, 140, 255, 255},   // Tr4  — violet
};

// All color access uses TH(s, field) directly in draw functions.
// kPairColor is the only remaining static array (same in both themes).

// Derive an R-channel color: same hue, lower brightness
static Color pair_color_r(int p) {
  Color c = kPairColor[p];
  c.r = (unsigned char)(c.r * 0.55f);
  c.g = (unsigned char)(c.g * 0.55f);
  c.b = (unsigned char)(c.b * 0.55f);
  return c;
}

// Fill color for stereo-width region (translucent pair color)
static Color pair_color_fill(int p, unsigned char alpha) {
  Color c = kPairColor[p];
  c.a = alpha;
  return c;
}

// Apply alpha to a color
static Color color_alpha(Color c, float a) {
  c.a = (unsigned char)(c.a * a);
  return c;
}

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------

static void   skope_init(skope_t *s, int argc, char **argv);
static void   skope_shutdown(skope_t *s);
static int    skope_try_connect_src(skope_t *s, int idx);
static void   skope_disconnect_src(skope_t *s, int idx);
static void   skope_rebuild_slots(skope_t *s);
static const skope_source_t *skope_primary_source(const skope_t *s);
static int    skope_poll(skope_t *s);
static int    skope_handle_input(skope_t *s);  // returns 1 if any input consumed
static void   skope_draw(skope_t *s);
static void   skope_draw_grid(Rectangle plot, int divs_x, int divs_y,
                               float dpi_scale, const skope_theme_t *th);
static int    frames_for_window(skope_t *s, int available);
static void   skope_draw_stacked(skope_t *s, const trace_t *t,
                                  Rectangle plot, float alpha);
static void   skope_draw_overlay(skope_t *s, const trace_t *t,
                                  Rectangle plot, float alpha);
static void draw_lissajous_cell(skope_t *s, const trace_t *t, Rectangle cell, int p, float alpha, float rot);

static void   skope_draw_hud(skope_t *s, float hud_y, float hud_h);
static void   skope_draw_help(skope_t *s);
static void   skope_draw_buffer_overview(skope_t *s, Rectangle r);
static int    skope_find_auto_sync_ch(const float *samples, int frames,
                                      int ch, int *out_idx, float *out_fract);
static int    skope_find_trigger_ch(const skope_t *s, const float *samples,
                                    int frames, int ch, int *out_idx,
                                    float *out_fract);
static int    skope_ensure_sample_capacity(skope_t *s, uint32_t frames);
static int    skope_reader_window(const skred_scope_reader_t *reader,
                                  uint64_t first_frame, uint32_t count,
                                  float *output);
static const char *skope_pair_name(skope_t *s, int pair);
static float  skope_pair_db(skope_t *s, int pair);
static const char *text_mode_name(text_mode_t mode);
static double skope_now(void);
static void   skope_sleep(double s);
static uint64_t shm_load64(const volatile uint64_t *v);

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char **argv) {
  skope_t s;
  skope_init(&s, argc, argv);

  SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_WINDOW_HIGHDPI |
                 FLAG_VSYNC_HINT);
  // No MSAA — scope lines are mostly axis-aligned, MSAA costs GPU for nothing.
  // No SetTargetFPS — we drive timing ourselves so we only draw when needed.
  InitWindow(s.base_width, s.base_height, "skope  |  octetta");
  SetWindowMinSize(520, 360);
  SetTargetFPS(0);  // disable raylib's internal frame throttle entirely
  
  // Enable MSAA 4X hint BEFORE init window? No, raylib requires ConfigFlags before InitWindow.
  // Instead we just rely on our multi-pass analog glow which acts as antialiasing.

  Vector2 dpi = GetWindowScaleDPI();
  s.dpi_x = dpi.x > 0 ? dpi.x : 1.0f;
  s.dpi_y = dpi.y > 0 ? dpi.y : 1.0f;

  // Load the HD44780 bitmap font — must happen after InitWindow (GPU ready)
  int hd_scale = hd44780_pick_scale(s.dpi_y);
  g_hd_font    = hd44780_font_load(hd_scale, &g_hd_cell_w, &g_hd_cell_h);

  s.last_render_time = skope_now() - SKOPE_MIN_FRAME_S;  // allow first draw immediately
  s.needs_redraw = 1;

  while (!WindowShouldClose()) {
    double now = skope_now();

    // --- Handle input. Any keypress or window event sets needs_redraw. ---
    int had_input = skope_handle_input(&s);
    if (had_input) s.needs_redraw = 1;

    // --- Poll for new audio data. ---
    int got_new = skope_poll(&s);
    if (got_new) s.needs_redraw = 1;

    // --- Force a redraw every BLINK_INTERVAL_S so blinking indicators
    //     (HOLD, single-shot armed) stay live even when audio is silent. ---
    if (s.paused || s.trig_mode == TRIG_SINGLE) {
      if (now - s.last_render_time >= SKOPE_BLINK_INTERVAL_S)
        s.needs_redraw = 1;
    }

    // --- Render only if something changed AND enough time has passed. ---
    double since_last = now - s.last_render_time;
    if (s.needs_redraw && since_last >= SKOPE_MIN_FRAME_S) {
      BeginDrawing();
      ClearBackground(s.theme->bezel);
      skope_draw(&s);
      EndDrawing();
      s.last_render_time = skope_now();
      s.needs_redraw = 0;
    } else {
      // Nothing to draw yet — sleep for one poll interval so we don't spin.
      // Cap sleep to remaining time until next allowed render in case we're
      // just waiting out the frame interval after a burst of audio.
      double sleep_s = SKOPE_POLL_INTERVAL_S;
      if (s.needs_redraw) {
        // We want to draw but haven't hit the frame interval yet — sleep
        // only the remaining interval, not a full poll period.
        double remaining = SKOPE_MIN_FRAME_S - since_last;
        if (remaining > 0 && remaining < sleep_s) sleep_s = remaining;
      }
      skope_sleep(sleep_s);
      // Process window events while sleeping so resize/close stay responsive.
      PollInputEvents();
    }
  }

  CloseWindow();
  skope_shutdown(&s);
  return 0;
}

// ---------------------------------------------------------------------------
// Init / shutdown
// ---------------------------------------------------------------------------

static void skope_parse_source_arg(const char *arg, char *name_out,
                                   size_t name_cap, int *filter_pair_out) {
  *filter_pair_out = -1;
  const char *colon = strrchr(arg, ':');
  if (colon && colon[1] >= '0' && colon[1] < '0' + SKOPE_NUM_PAIRS && !colon[2]) {
    size_t len = (size_t)(colon - arg);
    if (len >= name_cap) len = name_cap - 1;
    memcpy(name_out, arg, len);
    name_out[len] = '\0';
    *filter_pair_out = colon[1] - '0';
  } else {
    snprintf(name_out, name_cap, "%s", arg);
  }
}

static void skope_init(skope_t *s, int argc, char **argv) {
  memset(s, 0, sizeof(*s));

  uint32_t opt_rate = 48000;
  int opt_ch = 2;

  for (int i = 1; i < argc && s->num_sources < SKOPE_MAX_SOURCES; i++) {
    if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
      int r = atoi(argv[++i]);
      if (r >= 8000 && r <= 384000) opt_rate = (uint32_t)r;
    } else if (strcmp(argv[i], "--ch") == 0 && i + 1 < argc) {
      int c = atoi(argv[++i]);
      if (c == 1 || c == 2) opt_ch = c;
    } else if (strcmp(argv[i], "--stdin") == 0 || strcmp(argv[i], "-") == 0) {
      skope_source_t *src = &s->sources[s->num_sources++];
      src->kind = SRC_STDIN;
      src->reader.fd = -1;
      src->udp_sock = -1;
      src->last_connect_attempt = -1e9;
      src->filter_pair = 0;
      src->local_rate = opt_rate;
      src->local_ch = opt_ch;
      snprintf(src->name, sizeof(src->name), "stdin");
    } else if (strcmp(argv[i], "--udp") == 0 && i + 1 < argc) {
      int port = atoi(argv[++i]);
      skope_source_t *src = &s->sources[s->num_sources++];
      src->kind = SRC_UDP;
      src->reader.fd = -1;
      src->udp_sock = -1;
      src->last_connect_attempt = -1e9;
      src->filter_pair = 0;
      src->local_rate = opt_rate;
      src->local_ch = opt_ch;
      src->udp_port = port > 0 ? port : 9000;
      snprintf(src->name, sizeof(src->name), "udp:%d", src->udp_port);
    } else if (strcmp(argv[i], "--audio") == 0) {
      skope_source_t *src = &s->sources[s->num_sources++];
      src->kind = SRC_AUDIO;
      src->reader.fd = -1;
      src->udp_sock = -1;
      src->last_connect_attempt = -1e9;
      src->filter_pair = 0;
      src->local_rate = opt_rate;
      src->local_ch = opt_ch;
      snprintf(src->name, sizeof(src->name), "audio-in");
    } else {
      skope_source_t *src = &s->sources[s->num_sources++];
      src->kind = SRC_SHM;
      src->reader.fd = -1;
      src->udp_sock = -1;
      src->last_connect_attempt = -1e9;
      skope_parse_source_arg(argv[i], src->name, sizeof(src->name),
                             &src->filter_pair);
    }
  }

  if (s->num_sources == 0) {
    s->num_sources = 1;
    s->sources[0].kind = SRC_SHM;
    s->sources[0].reader.fd = -1;
    s->sources[0].udp_sock = -1;
    s->sources[0].last_connect_attempt = -1e9;
    s->sources[0].filter_pair = -1;
    snprintf(s->sources[0].name, sizeof(s->sources[0].name), "%s", kDefaultName);
  }

  snprintf(s->name, sizeof(s->name), "%s", s->sources[0].name);
  for (int i = 1; i < s->num_sources; i++) {
    size_t cur = strlen(s->name);
    if (cur + 2 < sizeof(s->name)) {
      snprintf(s->name + cur, sizeof(s->name) - cur, ", %s",
               s->sources[i].name);
    }
  }

  for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
    s->pairs[p].enabled      = 1;
    s->pairs[p].volts_per_div = 0.2f;
    s->pairs[p].offset_div   = 0.0f;
    s->pairs[p].viz_mode     = VIZ_TIME;
    s->slot_source[p] = (p < SKOPE_NUM_PAIRS) ? 0 : -1;
    s->slot_pair[p]   = p;
  }
  s->selected_pair = 0;

  s->trig_mode        = TRIG_AUTO;
  s->trig_edge        = EDGE_RISING;
  s->trig_pair        = 0;
  s->trig_independent = (s->num_sources > 1) ? 1 : 0;
  s->trig_level       = 0.0f;
  s->trig_holdoff_s   = 0.0f;
  s->last_trig_time   = -1e9;
  s->armed            = 1;

  s->view_mode     = VIEW_STACKED;
  s->persistence   = 0;
  s->persist_s     = 0.6f;
  s->time_per_div_s= 0.005f;
  s->show_grid     = 1;
  s->show_hud      = 1;
  s->show_help     = 0;
  s->show_meas     = 1;
  s->show_cursors  = 0;
  s->cur_x[0]      = 0.25f;
  s->cur_x[1]      = 0.75f;
  s->cur_y[0]      = 0.25f;
  s->cur_y[1]      = 0.75f;
  s->drag_cursor   = -1;
  s->shot_counter  = 0;
  s->paused        = 0;
  s->dark_mode     = 1;
  s->theme         = &kThemeDark;
  s->text_mode     = TEXT_LCD;  // K cycles LCD and Atari vector-style text

  s->base_width    = 1100;
  s->base_height   = 720;
  s->dpi_x         = 1.0f;
  s->dpi_y         = 1.0f;

  for (int i = 0; i < s->num_sources; i++) {
    s->sources[i].scratch = calloc((size_t)SKOPE_CAPTURE_FRAMES * RECORD_CHANNELS,
                                   sizeof(float));
  }
  for (int i = 0; i < SKOPE_TRACE_HISTORY; i++) {
    s->history[i].samples = calloc(
      (size_t)SKOPE_CAPTURE_FRAMES * RECORD_CHANNELS, sizeof(float));
  }
  s->history_head  = -1;
  s->history_count = 0;
  s->sample_capacity = SKOPE_CAPTURE_FRAMES;
  s->view_offset_frames = 0;
  s->view_dirty = 1;
  skope_rebuild_slots(s);
}

static void skope_shutdown(skope_t *s) {
  for (int i = 0; i < s->num_sources; i++) {
    skope_disconnect_src(s, i);
    free(s->sources[i].scratch);
  }
  UnloadFont(g_hd_font);
  for (int i = 0; i < SKOPE_TRACE_HISTORY; i++) free(s->history[i].samples);
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

static uint64_t shm_load64(const volatile uint64_t *v) {
#if defined(_WIN32) || defined(_WIN64)
  return (uint64_t)InterlockedOr64((volatile LONG64 *)v, 0);
#else
  return __atomic_load_n(v, __ATOMIC_ACQUIRE);
#endif
}

static void shm_store64(volatile uint64_t *v, uint64_t next) {
#if defined(_WIN32) || defined(_WIN64)
  InterlockedExchange64((volatile LONG64 *)v, (LONG64)next);
#else
  __atomic_store_n(v, next, __ATOMIC_RELEASE);
#endif
}

static void skope_local_push(skope_source_t *src, const float *in_frames, int n_frames) {
  if (!src || !src->local_ring || !in_frames || n_frames <= 0) return;
  uint32_t cap = src->local_cap;
  uint64_t wf  = shm_load64(&src->local_hdr.write_frame);
  uint64_t seq = shm_load64(&src->local_hdr.sequence);
  shm_store64(&src->local_hdr.sequence, seq + 1);
  int ch = src->local_ch < 1 ? 1 : (src->local_ch > 2 ? 2 : src->local_ch);
  for (int i = 0; i < n_frames; i++) {
    uint32_t idx = (uint32_t)((wf + (uint64_t)i) % cap);
    float l = in_frames[i * ch];
    float r = (ch == 2) ? in_frames[i * ch + 1] : l;
    src->local_ring[(size_t)idx * RECORD_CHANNELS + 0] = l;
    src->local_ring[(size_t)idx * RECORD_CHANNELS + 1] = r;
  }
  shm_store64(&src->local_hdr.write_frame, wf + (uint64_t)n_frames);
  shm_store64(&src->local_hdr.sequence, seq + 2);
}

#ifndef _WIN32
static void *skope_stdin_worker(void *arg) {
  skope_source_t *src = (skope_source_t *)arg;
  float buf[256 * 2];
  int ch = src->local_ch < 1 ? 1 : (src->local_ch > 2 ? 2 : src->local_ch);
  while (!src->local_stop) {
    size_t got = fread(buf, sizeof(float) * (size_t)ch, 256, stdin);
    if (got == 0) break;
    skope_local_push(src, buf, (int)got);
  }
  return NULL;
}
#else
static DWORD WINAPI skope_stdin_worker(LPVOID arg) {
  skope_source_t *src = (skope_source_t *)arg;
  float buf[256 * 2];
  int ch = src->local_ch < 1 ? 1 : (src->local_ch > 2 ? 2 : src->local_ch);
  while (!src->local_stop) {
    size_t got = fread(buf, sizeof(float) * (size_t)ch, 256, stdin);
    if (got == 0) break;
    skope_local_push(src, buf, (int)got);
  }
  return 0;
}
#endif

#ifdef SKOPE_HAVE_MINIAUDIO
static void skope_audio_capture_cb(ma_device *dev, void *out, const void *in, ma_uint32 n) {
  (void)out;
  if (!in || n == 0) return;
  skope_source_t *src = (skope_source_t *)dev->pUserData;
  skope_local_push(src, (const float *)in, (int)n);
}
#endif

static int skope_ensure_sample_capacity(skope_t *s, uint32_t frames) {
  if (frames <= s->sample_capacity) return 1;

  for (int i = 0; i < s->num_sources; i++) {
    float *new_scratch = realloc(s->sources[i].scratch,
                                 (size_t)frames * RECORD_CHANNELS * sizeof(float));
    if (!new_scratch) return 0;
    s->sources[i].scratch = new_scratch;
  }

  float *new_history[SKOPE_TRACE_HISTORY];
  for (int i = 0; i < SKOPE_TRACE_HISTORY; i++) {
    new_history[i] = realloc(s->history[i].samples,
                             (size_t)frames * RECORD_CHANNELS * sizeof(float));
    if (!new_history[i]) {
      for (int j = 0; j < i; j++) {
        s->history[j].samples = new_history[j];
      }
      return 0;
    }
  }

  for (int i = 0; i < SKOPE_TRACE_HISTORY; i++) {
    s->history[i].samples = new_history[i];
  }
  s->sample_capacity = frames;
  return 1;
}

static int skope_reader_window(const skred_scope_reader_t *reader,
                               uint64_t first_frame, uint32_t count,
                               float *output) {
  if (!reader || !reader->header || !output || count == 0) return -1;
  uint32_t capacity = reader->header->capacity_frames;
  if (capacity == 0 || count > capacity) return -1;

  for (int attempt = 0; attempt < 8; attempt++) {
    uint64_t sequence_before = shm_load64(&reader->header->sequence);
    if (sequence_before & 1) continue;

    uint64_t write_frame = shm_load64(&reader->header->write_frame);
    uint32_t available = write_frame < capacity
      ? (uint32_t)write_frame : capacity;
    uint64_t oldest = write_frame - available;
    if (first_frame < oldest || first_frame + count > write_frame) return 0;

    uint32_t offset = (uint32_t)(first_frame % capacity);
    uint32_t first_count = capacity - offset;
    if (first_count > count) first_count = count;
    memcpy(output, reader->frames + (size_t)offset * SKRED_SCOPE_CHANNELS,
           (size_t)first_count * SKRED_SCOPE_CHANNELS * sizeof(float));
    if (first_count < count) {
      memcpy(output + (size_t)first_count * SKRED_SCOPE_CHANNELS,
             reader->frames,
             (size_t)(count - first_count) * SKRED_SCOPE_CHANNELS * sizeof(float));
    }

    uint64_t sequence_after = shm_load64(&reader->header->sequence);
    if (sequence_before == sequence_after && !(sequence_after & 1))
      return (int)count;
  }
  return 0;
}

static const skope_source_t *skope_primary_source(const skope_t *s) {
  for (int i = 0; i < s->num_sources; i++) {
    if (s->sources[i].connected && s->sources[i].reader.header)
      return &s->sources[i];
  }
  return &s->sources[0];
}

static void skope_rebuild_slots(skope_t *s) {
  if (s->num_sources == 1 && s->sources[0].filter_pair < 0) {
    for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
      s->slot_source[p] = 0;
      s->slot_pair[p]   = p;
    }
    return;
  }

  int slot = 0;
  for (int i = 0; i < s->num_sources && slot < SKOPE_NUM_PAIRS; i++) {
    const skope_source_t *src = &s->sources[i];
    if (src->filter_pair >= 0) {
      s->slot_source[slot] = i;
      s->slot_pair[slot]   = src->filter_pair;
      s->pairs[slot].enabled = 1;
      slot++;
      continue;
    }
    uint32_t mask = (src->connected && src->reader.header)
      ? src->reader.header->channel_mask : 0x3u;
    int added = 0;
    for (int p = 0; p < SKOPE_NUM_PAIRS && slot < SKOPE_NUM_PAIRS; p++) {
      uint32_t pair_bits = (0x3u << (p * 2));
      if (mask & pair_bits) {
        s->slot_source[slot] = i;
        s->slot_pair[slot]   = p;
        s->pairs[slot].enabled = 1;
        slot++;
        added = 1;
      }
    }
    if (!added && slot < SKOPE_NUM_PAIRS) {
      s->slot_source[slot] = i;
      s->slot_pair[slot]   = 0;
      s->pairs[slot].enabled = 1;
      slot++;
    }
  }
  for (int p = slot; p < SKOPE_NUM_PAIRS; p++) {
    s->slot_source[p] = -1;
    s->slot_pair[p]   = 0;
    s->pairs[p].enabled = 0;
  }
}

static const char *skope_pair_name(skope_t *s, int pair) {
  if (pair < 0 || pair >= SKOPE_NUM_PAIRS) return "?";
  int si = s->slot_source[pair];
  int sp = s->slot_pair[pair];
  if (si < 0 || si >= s->num_sources) return "-";
  const skope_source_t *src = &s->sources[si];
  const char *base = kDefaultPairName[sp];
  if (src->connected && src->reader.header &&
      sp >= 0 && sp < (int)src->reader.header->track_count &&
      src->reader.header->track_name[sp][0]) {
    base = src->reader.header->track_name[sp];
  }
  if (s->num_sources == 1) return base;
  char tmp[48];
  snprintf(tmp, sizeof(tmp), "%.10s:%.8s", src->name, base);
  memcpy(s->slot_label[pair], tmp, sizeof(s->slot_label[pair]));
  return s->slot_label[pair];
}

static float skope_pair_db(skope_t *s, int pair) {
  if (pair < 0 || pair >= SKOPE_NUM_PAIRS) return NAN;
  int si = s->slot_source[pair];
  int sp = s->slot_pair[pair];
  if (si < 0 || si >= s->num_sources) return NAN;
  const skope_source_t *src = &s->sources[si];
  if (src->connected && src->reader.header &&
      sp >= 0 && sp < (int)src->reader.header->track_count) {
    return src->reader.header->track_volume_db[sp];
  }
  return NAN;
}

static const char *text_mode_name(text_mode_t mode) {
  switch (mode) {
    case TEXT_LCD:     return "LCD";
    case TEXT_ATARI:   return "ATARI";
    default:           return "?";
  }
}

static void skope_init_local_ring(skope_source_t *src) {
  src->local_cap = SKOPE_CAPTURE_FRAMES;
  if (!src->local_ring) {
    src->local_ring = (float *)calloc(
      (size_t)src->local_cap * RECORD_CHANNELS, sizeof(float));
  }
  memset(&src->local_hdr, 0, sizeof(src->local_hdr));
  src->local_hdr.magic            = SKRED_SCOPE_MAGIC;
  src->local_hdr.version          = SKRED_SCOPE_VERSION;
  src->local_hdr.header_bytes     = sizeof(src->local_hdr);
  src->local_hdr.sample_rate      = src->local_rate ? src->local_rate : 48000;
  src->local_hdr.channel_count    = SKRED_SCOPE_CHANNELS;
  src->local_hdr.capacity_frames  = src->local_cap;
  src->local_hdr.channel_mask     = 0x3u;
  src->local_hdr.track_count      = 1;
  src->local_hdr.track_name_bytes = SKRED_SCOPE_TRACK_NAME_MAX;
  src->local_hdr.generation       = 1;
  src->local_hdr.active           = 1;
  src->local_hdr.track_volume_db[0] = NAN;
  snprintf(src->local_hdr.track_name[0], SKRED_SCOPE_TRACK_NAME_MAX,
           "%s", src->name);
  src->reader.header = &src->local_hdr;
  src->reader.frames = src->local_ring;
  snprintf(src->reader.name, sizeof(src->reader.name), "%s", src->name);
}

static int skope_try_connect_src(skope_t *s, int idx) {
  skope_source_t *src = &s->sources[idx];
  if (src->kind == SRC_SHM) {
    if (scope_ipc_reader_open(&src->reader, src->name) != 0) return 0;
    src->connected           = 1;
    src->last_write_frame    = shm_load64(&src->reader.header->write_frame);
    src->last_generation     = src->reader.header->generation;
    src->last_event_sequence = src->reader.header->event_sequence;
    skope_ensure_sample_capacity(s, src->reader.header->capacity_frames);
    skope_rebuild_slots(s);
    return 1;
  }

  skope_init_local_ring(src);
  if (!src->local_ring) return 0;

  if (src->kind == SRC_STDIN) {
    src->local_stop = 0;
#ifndef _WIN32
    if (pthread_create(&src->stdin_thread, NULL, skope_stdin_worker, src) != 0) return 0;
#else
    src->stdin_thread = CreateThread(NULL, 0, skope_stdin_worker, src, 0, NULL);
    if (!src->stdin_thread) return 0;
#endif
    src->stdin_thread_active = 1;
  } else if (src->kind == SRC_UDP) {
#ifdef _WIN32
    static int wsa_ok = 0;
    if (!wsa_ok) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); wsa_ok = 1; }
    SOCKET fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == INVALID_SOCKET) return 0;
    u_long nb = 1;
    ioctlsocket(fd, FIONBIO, &nb);
#else
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&opt, sizeof(opt));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons((uint16_t)src->udp_port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
#ifdef _WIN32
      closesocket(fd);
#else
      close(fd);
#endif
      return 0;
    }
    src->udp_sock = fd;
  } else if (src->kind == SRC_AUDIO) {
#ifdef SKOPE_HAVE_MINIAUDIO
    ma_device_config cfg = ma_device_config_init(ma_device_type_capture);
    cfg.capture.format   = ma_format_f32;
    cfg.capture.channels = (ma_uint32)(src->local_ch == 1 ? 1 : 2);
    cfg.sampleRate       = src->local_rate ? src->local_rate : 48000;
    cfg.dataCallback     = skope_audio_capture_cb;
    cfg.pUserData        = src;
    if (ma_device_init(NULL, &cfg, &src->audio_dev) != MA_SUCCESS ||
        ma_device_start(&src->audio_dev) != MA_SUCCESS) {
      return 0;
    }
    src->audio_started = 1;
#else
    fprintf(stderr, "skope: --audio requires miniaudio (not compiled in)\n");
    return 0;
#endif
  }

  src->connected        = 1;
  src->last_write_frame = 0;
  src->last_generation  = 1;
  skope_ensure_sample_capacity(s, src->local_cap);
  skope_rebuild_slots(s);
  return 1;
}

static void skope_disconnect_src(skope_t *s, int idx) {
  skope_source_t *src = &s->sources[idx];
  if (!src->connected) return;
  if (src->kind == SRC_SHM) {
    scope_ipc_reader_close(&src->reader);
  } else {
    src->local_stop = 1;
    if (src->stdin_thread_active) {
#ifndef _WIN32
      pthread_detach(src->stdin_thread);
#else
      CloseHandle(src->stdin_thread);
#endif
      src->stdin_thread_active = 0;
    }
    if (src->udp_sock >= 0) {
#ifdef _WIN32
      closesocket(src->udp_sock);
      src->udp_sock = INVALID_SOCKET;
#else
      close(src->udp_sock);
      src->udp_sock = -1;
#endif
    }
#ifdef SKOPE_HAVE_MINIAUDIO
    if (src->audio_started) {
      ma_device_uninit(&src->audio_dev);
      src->audio_started = 0;
    }
#endif
    free(src->local_ring);
    src->local_ring = NULL;
    src->reader.header = NULL;
    src->reader.frames = NULL;
  }
  src->connected = 0;
  skope_rebuild_slots(s);
}

// ---------------------------------------------------------------------------
// Timing
// ---------------------------------------------------------------------------

static double skope_now(void) {
#if defined(_WIN32)
  static LARGE_INTEGER freq = {0};
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER now; QueryPerformanceCounter(&now);
  return (double)now.QuadPart / (double)freq.QuadPart;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
}

static void skope_sleep(double sec) {
  if (sec <= 0) return;
#if defined(_WIN32)
  Sleep((DWORD)(sec * 1000.0));
#else
  struct timespec ts;
  ts.tv_sec  = (time_t)sec;
  ts.tv_nsec = (long)((sec - ts.tv_sec) * 1e9);
  nanosleep(&ts, NULL);
#endif
}

// ---------------------------------------------------------------------------
// Poll / acquire
// ---------------------------------------------------------------------------

static int skope_find_auto_sync_ch(const float *samples, int frames, int ch,
                                   int *out_idx, float *out_fract) {
  if (frames < 2) return 0;

  float max_val = 0.0f;
  for (int i = 0; i < frames; i++) {
    float v = fabsf(samples[(size_t)i * RECORD_CHANNELS + ch]);
    if (v > max_val) max_val = v;
  }
  if (max_val < 0.001f) return 0;

  // 1-pole LPF on trigger detection only so formant/noise ripples don't
  // cause horizontal snapping between sub-harmonics.
  const float alpha = 0.08f;
  float hyst = fmaxf(0.002f, fminf(0.05f, max_val * 0.1f));
  float lpf = samples[ch];
  int trig_armed = (lpf <= -hyst);

  float max_slope = 0.0f;
  int best_idx = -1;
  float best_fract = 0.0f;

  int search_start = frames / 3;
  if (search_start < 1) search_start = 1;
  for (int i = 1; i < frames; i++) {
    float raw = samples[(size_t)i * RECORD_CHANNELS + ch];
    float prev_lpf = lpf;
    lpf += alpha * (raw - lpf);
    if (lpf <= -hyst) trig_armed = 1;
    if (i >= search_start && trig_armed && prev_lpf <= 0.0f && lpf >= 0.0f) {
      float slope = lpf - prev_lpf;
      if (slope > max_slope) {
        max_slope = slope;
        best_idx = i;
        best_fract = (0.0f - prev_lpf) / (slope + 1e-6f);
      }
      trig_armed = 0;
    }
  }

  if (best_idx > 0) {
    if (out_idx) *out_idx = best_idx;
    if (out_fract) *out_fract = best_fract;
    return 1;
  }
  return 0;
}

static int skope_find_trigger_ch(const skope_t *s, const float *samples,
                                 int frames, int ch, int *out_idx,
                                 float *out_fract) {
  if (frames < 2) return 0;
  float level = s->trig_level;
  const float alpha = 0.12f;
  const float hyst  = 0.025f;
  float lpf = samples[ch];
  int trig_armed = (s->trig_edge == EDGE_RISING)
    ? (lpf < level - hyst)
    : (lpf > level + hyst);

  int search_start = frames / 3;
  if (search_start < 1) search_start = 1;
  for (int i = 1; i < frames; i++) {
    float raw = samples[(size_t)i * RECORD_CHANNELS + ch];
    float prev_lpf = lpf;
    lpf += alpha * (raw - lpf);
    if (s->trig_edge == EDGE_RISING) {
      if (lpf < level - hyst) trig_armed = 1;
      if (i >= search_start && trig_armed && prev_lpf <= level && lpf >= level) {
        if (out_idx) *out_idx = i;
        if (out_fract) *out_fract = (level - prev_lpf) / (lpf - prev_lpf + 1e-6f);
        return 1;
      }
    } else {
      if (lpf > level + hyst) trig_armed = 1;
      if (i >= search_start && trig_armed && prev_lpf >= level && lpf <= level) {
        if (out_idx) *out_idx = i;
        if (out_fract) *out_fract = (prev_lpf - level) / (prev_lpf - lpf + 1e-6f);
        return 1;
      }
    }
  }
  return 0;
}

static int skope_align_source_pair(const skope_t *s, const float *scratch,
                                   int count, int win, int pair, double now,
                                   int *out_src_offset, int *out_trig_idx,
                                   float *out_trig_fract, int *out_have_trig) {
  int trig_idx = 0;
  float trig_fract = 0.0f;
  int have_trig = 0;
  int ch = pair * 2;

  if (s->trig_mode == TRIG_AUTO) {
    have_trig = skope_find_auto_sync_ch(scratch, count, ch, &trig_idx, &trig_fract);
  } else {
    have_trig = skope_find_trigger_ch(s, scratch, count, ch, &trig_idx, &trig_fract);
  }

  if (s->view_offset_frames == 0 &&
      (s->trig_mode == TRIG_NORMAL || s->trig_mode == TRIG_SINGLE)) {
    if (!have_trig) return 0;
    if (s->trig_mode == TRIG_SINGLE && !s->armed) return 0;
    if (now - s->last_trig_time < (double)s->trig_holdoff_s) return 0;
  }

  int src_offset = 0;
  if (s->view_offset_frames == 0 && have_trig) {
    int lead = (int)(0.2f * win);
    src_offset = trig_idx - lead;
    if (src_offset < 0) src_offset = 0;
  }
  *out_src_offset = src_offset;
  *out_trig_idx   = trig_idx;
  *out_trig_fract = trig_fract;
  *out_have_trig  = have_trig;
  return 1;
}

static int skope_poll(skope_t *s) {
  double now = skope_now();
  int any_connected = 0;
  int any_new = 0;
  int src_counts[SKOPE_MAX_SOURCES] = {0};
  uint64_t src_first[SKOPE_MAX_SOURCES] = {0};

  int win = frames_for_window(s, (int)s->sample_capacity);

  for (int i = 0; i < s->num_sources; i++) {
    skope_source_t *src = &s->sources[i];
    if (!src->connected) {
      if (now - src->last_connect_attempt >= SKOPE_RECONNECT_S) {
        src->last_connect_attempt = now;
        skope_try_connect_src(s, i);
      }
      if (!src->connected) continue;
    }

    if (!src->reader.header ||
        shm_load64(&src->reader.header->active) == 0 ||
        src->reader.header->generation != src->last_generation) {
      skope_disconnect_src(s, i);
      src->last_connect_attempt = -1e9;
      continue;
    }

    any_connected = 1;
    if (s->paused && !s->view_dirty) continue;

    if (src->kind == SRC_UDP && src->udp_sock >= 0) {
      float pkt_buf[1024];
      int ch = src->local_ch < 1 ? 1 : (src->local_ch > 2 ? 2 : src->local_ch);
      for (int p = 0; p < 32; p++) {
        int got = (int)recvfrom(src->udp_sock, (char *)pkt_buf, sizeof(pkt_buf), 0, NULL, NULL);
        if (got <= 0) break;
        int n_frames = got / (int)(sizeof(float) * (size_t)ch);
        if (n_frames > 0) skope_local_push(src, pkt_buf, n_frames);
      }
    }

    uint64_t wf = shm_load64(&src->reader.header->write_frame);
    if (wf != src->last_write_frame || s->view_dirty) {
      src->last_write_frame = wf;
      any_new = 1;
    }

    if (src->kind == SRC_SHM) {
      skred_scope_event_t events[4];
      int event_count = scope_ipc_reader_latest_events(
        &src->reader, &src->last_event_sequence, events, 4);
      if (event_count > 0) {
        src->pending_event_frame = events[event_count - 1].frame;
        src->has_pending_event   = 1;
        if (s->num_sources > 1) {
          snprintf(s->status_text, sizeof(s->status_text), "[%.10s] %s",
                   src->name, events[event_count - 1].text);
        } else {
          snprintf(s->status_text, sizeof(s->status_text), "%s",
                   events[event_count - 1].text);
        }
        s->needs_redraw = 1;
      }
    }
  }

  s->connected = any_connected;
  if (!any_connected || !any_new) return 0;
  if (s->paused && !s->view_dirty) return 0;

  // Read latest fetch window from each connected source
  for (int i = 0; i < s->num_sources; i++) {
    skope_source_t *src = &s->sources[i];
    if (!src->connected || !src->reader.header) continue;
    uint32_t capacity = src->reader.header->capacity_frames;
    if (!skope_ensure_sample_capacity(s, capacity)) continue;

    uint64_t wf = shm_load64(&src->reader.header->write_frame);
    uint32_t available = wf < capacity ? (uint32_t)wf : capacity;
    if (available < 2) continue;
    uint64_t oldest = wf - available;

    int src_win = frames_for_window(s, (int)available);
    if (i == 0 || src_win < win) win = src_win;
    uint64_t max_offset = available > (uint32_t)src_win
      ? (uint64_t)(available - (uint32_t)src_win) : 0;
    if (s->view_offset_frames > max_offset)
      s->view_offset_frames = max_offset;

    uint32_t fetch = (uint32_t)src_win * 2u;
    if (fetch > capacity) fetch = capacity;

    uint64_t visible_end = wf - s->view_offset_frames;
    if (s->trig_mode == TRIG_EVENT && src->kind == SRC_SHM) {
      if (!src->has_pending_event) continue;
      uint64_t ev_end = src->pending_event_frame + (uint64_t)(src_win * 8 / 10);
      if (ev_end < oldest + fetch) ev_end = oldest + fetch;
      if (ev_end > wf) ev_end = wf;
      visible_end = ev_end;
    } else {
      if (visible_end < oldest + fetch) visible_end = oldest + fetch;
      if (visible_end > wf) visible_end = wf;
    }
    uint64_t first = visible_end - fetch;

    int count = skope_reader_window(&src->reader, first, fetch, src->scratch);
    if (count > 0) {
      src_counts[i] = count;
      src_first[i]  = first;
    }
  }

  int next = (s->history_head + 1) % SKOPE_TRACE_HISTORY;
  trace_t *dst = &s->history[next];

  if (s->num_sources == 1 && !s->trig_independent &&
      s->sources[0].filter_pair < 0) {
    int count = src_counts[0];
    if (count <= 0) return 0;
    int src_offset = 0, trig_idx = 0, have_trig = 0;
    float trig_fract = 0.0f;
    if (s->trig_mode == TRIG_EVENT) {
      if (!s->sources[0].has_pending_event) return 0;
      s->sources[0].has_pending_event = 0;
      uint64_t ev_f = s->sources[0].pending_event_frame;
      int lead = (int)(0.2f * win);
      if (ev_f >= src_first[0] + (uint64_t)lead && ev_f < src_first[0] + (uint64_t)count) {
        trig_idx = (int)(ev_f - src_first[0]);
        src_offset = trig_idx - lead;
      }
      have_trig = 1;
    } else {
      if (!skope_align_source_pair(s, s->sources[0].scratch, count, win,
                                   s->trig_pair, now, &src_offset, &trig_idx,
                                   &trig_fract, &have_trig)) {
        return 0;
      }
    }
    if (s->view_offset_frames == 0 &&
        (s->trig_mode == TRIG_NORMAL || s->trig_mode == TRIG_SINGLE)) {
      s->last_trig_time = now;
      if (s->trig_mode == TRIG_SINGLE) s->armed = 0;
    }
    int copy_count = count - src_offset;
    if (copy_count > win) copy_count = win;
    if (copy_count > 0) {
      memcpy(dst->samples,
             s->sources[0].scratch + (size_t)src_offset * RECORD_CHANNELS,
             (size_t)copy_count * RECORD_CHANNELS * sizeof(float));
    }
    dst->frame_count = copy_count;
    dst->first_frame = src_first[0] + (uint64_t)src_offset;
    dst->captured_at = now;
    dst->valid = 1;
    dst->trig_fract = have_trig ? trig_fract : 0.0f;
    dst->trig_idx = have_trig ? (trig_idx - src_offset) : 0;
  } else {
    // Independent per-band / multi-source assembly into dst->samples
    int out_frames = win;
    if (out_frames < 2) return 0;
    memset(dst->samples, 0, (size_t)out_frames * RECORD_CHANNELS * sizeof(float));

    int primary_trig_idx = 0;
    float primary_trig_fract = 0.0f;
    int primary_have_trig = 0;
    uint64_t primary_first = src_first[0];

    if (s->trig_mode == TRIG_EVENT) {
      int any_ev = 0;
      for (int i = 0; i < s->num_sources; i++) {
        if (s->sources[i].has_pending_event) { any_ev = 1; s->sources[i].has_pending_event = 0; }
      }
      if (!any_ev) return 0;
    }

    for (int slot = 0; slot < SKOPE_NUM_PAIRS; slot++) {
      int si = s->slot_source[slot];
      int sp = s->slot_pair[slot];
      if (si < 0 || si >= s->num_sources || src_counts[si] <= 0) continue;

      const skope_source_t *src = &s->sources[si];
      int count = src_counts[si];
      int trig_ch_pair = s->trig_independent ? sp : s->slot_pair[s->trig_pair];
      int src_offset = 0, trig_idx = 0, have_trig = 0;
      float trig_fract = 0.0f;

      if (!skope_align_source_pair(s, src->scratch, count, win, trig_ch_pair,
                                   now, &src_offset, &trig_idx, &trig_fract,
                                   &have_trig)) {
        if (slot == s->selected_pair) return 0;
        src_offset = 0;
      }

      int copy_count = count - src_offset;
      if (copy_count > out_frames) copy_count = out_frames;
      for (int f = 0; f < copy_count; f++) {
        dst->samples[(size_t)f * RECORD_CHANNELS + slot * 2] =
          src->scratch[(size_t)(src_offset + f) * RECORD_CHANNELS + sp * 2];
        dst->samples[(size_t)f * RECORD_CHANNELS + slot * 2 + 1] =
          src->scratch[(size_t)(src_offset + f) * RECORD_CHANNELS + sp * 2 + 1];
      }
      if (slot == s->selected_pair) {
        primary_trig_idx   = have_trig ? (trig_idx - src_offset) : 0;
        primary_trig_fract = have_trig ? trig_fract : 0.0f;
        primary_have_trig  = have_trig;
        primary_first      = src_first[si] + (uint64_t)src_offset;
      }
    }

    if (s->view_offset_frames == 0 &&
        (s->trig_mode == TRIG_NORMAL || s->trig_mode == TRIG_SINGLE)) {
      s->last_trig_time = now;
      if (s->trig_mode == TRIG_SINGLE) s->armed = 0;
    }

    dst->frame_count = out_frames;
    dst->first_frame = primary_first;
    dst->captured_at = now;
    dst->valid = 1;
    dst->trig_fract = primary_have_trig ? primary_trig_fract : 0.0f;
    dst->trig_idx   = primary_trig_idx;
  }

  s->history_head = next;
  if (s->history_count < SKOPE_TRACE_HISTORY) s->history_count++;
  s->view_dirty = 0;
  return 1;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

static int skope_handle_input(skope_t *s) {
  // Detect any activity up front. IsKeyDown covers held keys (arrows, comma,
  // period). For the rest, individual IsKeyPressed calls below set changed=1.
  // Window resize/move is detected via raylib's IsWindowResized().
  int held = IsKeyDown(KEY_UP)     || IsKeyDown(KEY_DOWN) ||
             IsKeyDown(KEY_COMMA)  || IsKeyDown(KEY_PERIOD);
  int changed = held || IsWindowResized();
  // 0-4: toggle pairs/tracks
  for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
    if (IsKeyPressed(KEY_ZERO + p)) {
      s->pairs[p].enabled = !s->pairs[p].enabled;
      changed = 1;
    }
  }

  // [ / ]: cycle selected pair
  if (IsKeyPressed(KEY_LEFT_BRACKET)) {
    s->selected_pair = (s->selected_pair - 1 + SKOPE_NUM_PAIRS) % SKOPE_NUM_PAIRS;
    changed = 1;
  }
  if (IsKeyPressed(KEY_RIGHT_BRACKET)) {
    s->selected_pair = (s->selected_pair + 1) % SKOPE_NUM_PAIRS;
    changed = 1;
  }

  // + / - : amplitude scale for selected pair
  if (IsKeyPressed(KEY_EQUAL) || IsKeyPressed(KEY_KP_ADD)) {
    s->pairs[s->selected_pair].volts_per_div *= 0.5f;
    if (s->pairs[s->selected_pair].volts_per_div < 0.001f)
      s->pairs[s->selected_pair].volts_per_div = 0.001f;
    changed = 1;
  }
  if (IsKeyPressed(KEY_MINUS) || IsKeyPressed(KEY_KP_SUBTRACT)) {
    s->pairs[s->selected_pair].volts_per_div *= 2.0f;
    if (s->pairs[s->selected_pair].volts_per_div > 100.f)
      s->pairs[s->selected_pair].volts_per_div = 100.f;
    changed = 1;
  }

  // , / .: vertical offset for selected pair (continuous while held)
  // GetFrameTime() returns 0 when SetTargetFPS(0) and no frame has run yet —
  // use a fixed step rate based on elapsed time instead.
  {
    static double last_pos_t = 0;
    double now_pos = skope_now();
    float dt = (float)(now_pos - last_pos_t);
    if (last_pos_t == 0) dt = 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    last_pos_t = now_pos;
    float pos_step = dt * 4.0f;
    if (IsKeyDown(KEY_COMMA))  { s->pairs[s->selected_pair].offset_div -= pos_step; changed = 1; }
    if (IsKeyDown(KEY_PERIOD)) { s->pairs[s->selected_pair].offset_div += pos_step; changed = 1; }
  }

  // Trigger mode: T
  if (IsKeyPressed(KEY_T)) {
    s->trig_mode = (trig_mode_t)((s->trig_mode + 1) % TRIG_COUNT);
    if (s->trig_mode == TRIG_SINGLE) s->armed = 1;
    changed = 1;
  }

  // Trigger edge: E
  if (IsKeyPressed(KEY_E)) {
    s->trig_edge = (trig_edge_t)((s->trig_edge + 1) % EDGE_COUNT);
    changed = 1;
  }

  // Independent/linked trigger: I
  if (IsKeyPressed(KEY_I)) {
    s->trig_independent = !s->trig_independent;
    s->view_dirty = 1;
    changed = 1;
  }

  // Trigger pair: F1-F5
  for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
    if (IsKeyPressed(KEY_F1 + p)) { s->trig_pair = p; changed = 1; }
  }

  // Trigger level: UP/DOWN (held keys — already counted in `held` above)
  {
    static double last_trig_t = 0;
    double now_trig = skope_now();
    float dt = (float)(now_trig - last_trig_t);
    if (last_trig_t == 0) dt = 0.0f;
    if (dt > 0.1f) dt = 0.1f;
    last_trig_t = now_trig;

    float lstep = (IsKeyDown(KEY_LEFT_SHIFT)||IsKeyDown(KEY_RIGHT_SHIFT))
      ? 1.0f : 0.2f;
    if (IsKeyDown(KEY_UP))   { s->trig_level += lstep * dt; changed = 1; }
    if (IsKeyDown(KEY_DOWN)) { s->trig_level -= lstep * dt; changed = 1; }
    if (s->trig_level >  2.f) s->trig_level =  2.f;
    if (s->trig_level < -2.f) s->trig_level = -2.f;
  }

  // Re-arm: A
  if (IsKeyPressed(KEY_A)) { s->armed = 1; changed = 1; }

  // Holdoff: H / shift+H
  if (IsKeyPressed(KEY_H)) {
    int shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
    s->trig_holdoff_s += shift ? -0.001f : 0.001f;
    if (s->trig_holdoff_s < 0) s->trig_holdoff_s = 0;
    changed = 1;
  }

  // Time/div: LEFT/RIGHT. Shift+LEFT/RIGHT scrolls the visible window
  // through the shared-memory buffer instead.
  int shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
  if (shift && (IsKeyPressed(KEY_LEFT) || IsKeyPressed(KEY_RIGHT))) {
    const skope_source_t *psrc = skope_primary_source(s);
    uint32_t capacity = psrc->connected && psrc->reader.header
      ? psrc->reader.header->capacity_frames : s->sample_capacity;
    uint64_t wf = psrc->connected && psrc->reader.header
      ? shm_load64(&psrc->reader.header->write_frame) : 0;
    uint32_t available = wf < capacity ? (uint32_t)wf : capacity;
    int win_i = frames_for_window(s, available > 1 ? (int)available : 2);
    uint64_t max_offset = available > (uint32_t)win_i
      ? (uint64_t)(available - (uint32_t)win_i) : 0;
    uint64_t step = (uint64_t)(win_i / 4);
    if (step < 1) step = 1;

    if (IsKeyPressed(KEY_LEFT)) {
      uint64_t next = s->view_offset_frames + step;
      s->view_offset_frames = next > max_offset ? max_offset : next;
    }
    if (IsKeyPressed(KEY_RIGHT)) {
      s->view_offset_frames = s->view_offset_frames > step
      ? s->view_offset_frames - step : 0;
    }
    s->view_dirty = 1;
    changed = 1;
  } else if (IsKeyPressed(KEY_RIGHT)) {
    s->time_per_div_s *= 2.0f;
    if (s->time_per_div_s > 1.0f) s->time_per_div_s = 1.0f;
    s->view_offset_frames = 0;
    s->view_dirty = 1;
    changed = 1;
  } else if (IsKeyPressed(KEY_LEFT)) {
    s->time_per_div_s *= 0.5f;
    if (s->time_per_div_s < 0.00005f) s->time_per_div_s = 0.00005f;
    s->view_offset_frames = 0;
    s->view_dirty = 1;
    changed = 1;
  }

  // View mode: V
  if (IsKeyPressed(KEY_V)) {
    if (IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT)) {
        s->view_mode = (view_mode_t)((s->view_mode + 1) % VIEW_COUNT);
    } else {
        s->pairs[s->selected_pair].viz_mode = (pair_viz_mode_t)((s->pairs[s->selected_pair].viz_mode + 1) % VIZ_COUNT);
    }
    changed = 1;
  }

  // Persistence: P
  if (IsKeyPressed(KEY_P)) { s->persistence = !s->persistence; changed = 1; }

  // Pause: SPACE
  if (IsKeyPressed(KEY_SPACE)) { s->paused = !s->paused; changed = 1; }

  // Grid: G
  if (IsKeyPressed(KEY_G)) { s->show_grid = !s->show_grid; changed = 1; }

  // L — toggle light/dark theme
  if (IsKeyPressed(KEY_L)) {
    s->dark_mode = !s->dark_mode;
    s->theme = s->dark_mode ? &kThemeDark : &kThemeLight;
    changed = 1;
  }

  // K — cycle bitmap LCD and Atari vector-style stroke font
  if (IsKeyPressed(KEY_K)) {
    s->text_mode = (text_mode_t)((s->text_mode + 1) % TEXT_COUNT);
    changed = 1;
  }

  // HUD: D
  if (IsKeyPressed(KEY_D)) { s->show_hud = !s->show_hud; changed = 1; }

  // Help: /
  if (IsKeyPressed(KEY_SLASH)) { s->show_help = !s->show_help; changed = 1; }

  // AC/DC coupling for selected pair: U
  if (IsKeyPressed(KEY_U)) {
    s->pairs[s->selected_pair].ac_coupled = !s->pairs[s->selected_pair].ac_coupled;
    changed = 1;
  }

  // Measurements readout toggle: M
  if (IsKeyPressed(KEY_M)) { s->show_meas = !s->show_meas; changed = 1; }

  // Cursors toggle: C
  if (IsKeyPressed(KEY_C)) { s->show_cursors = !s->show_cursors; changed = 1; }

  // Screenshot capture: S
  if (IsKeyPressed(KEY_S)) {
    char fname[64];
    snprintf(fname, sizeof(fname), "skope-%04d.png", ++s->shot_counter);
    TakeScreenshot(fname);
    snprintf(s->status_text, sizeof(s->status_text), "SAVED %.32s", fname);
    changed = 1;
  }

  // Export trace CSV + WAV: W
  if (IsKeyPressed(KEY_W) && s->history_head >= 0) {
    trace_t *ct = &s->history[s->history_head];
    if (ct->valid && ct->frame_count > 0) {
      int id = ++s->export_counter;
      char csv_name[64], wav_name[64];
      snprintf(csv_name, sizeof(csv_name), "skope-%04d.csv", id);
      snprintf(wav_name, sizeof(wav_name), "skope-%04d.wav", id);

      FILE *fc = fopen(csv_name, "w");
      if (fc) {
        fprintf(fc, "frame");
        for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
          if (s->pairs[p].enabled) fprintf(fc, ",p%d_L,p%d_R", p, p);
        }
        fprintf(fc, "\n");
        for (int i = 0; i < ct->frame_count; i++) {
          fprintf(fc, "%" PRIu64, ct->first_frame + (uint64_t)i);
          for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
            if (s->pairs[p].enabled) {
              fprintf(fc, ",%.6f,%.6f",
                      ct->samples[(size_t)i * RECORD_CHANNELS + p * 2],
                      ct->samples[(size_t)i * RECORD_CHANNELS + p * 2 + 1]);
            }
          }
          fprintf(fc, "\n");
        }
        fclose(fc);
      }

      const skope_source_t *psrc = skope_primary_source(s);
      uint32_t rate = psrc->connected && psrc->reader.header && psrc->reader.header->sample_rate
        ? psrc->reader.header->sample_rate : 48000;
      FILE *fw = fopen(wav_name, "wb");
      if (fw) {
        uint32_t n = (uint32_t)ct->frame_count;
        uint32_t data_bytes = n * 2u * 2u;
        uint32_t riff_bytes = 36u + data_bytes;
        uint32_t byte_rate = rate * 4u;
        uint16_t ch = 2, align = 4, bits = 16, fmt_tag = 1;
        uint32_t fmt_sz = 16;
        fwrite("RIFF", 1, 4, fw); fwrite(&riff_bytes, 4, 1, fw); fwrite("WAVE", 1, 4, fw);
        fwrite("fmt ", 1, 4, fw); fwrite(&fmt_sz, 4, 1, fw); fwrite(&fmt_tag, 2, 1, fw);
        fwrite(&ch, 2, 1, fw); fwrite(&rate, 4, 1, fw); fwrite(&byte_rate, 4, 1, fw);
        fwrite(&align, 2, 1, fw); fwrite(&bits, 2, 1, fw);
        fwrite("data", 1, 4, fw); fwrite(&data_bytes, 4, 1, fw);
        int sp = s->selected_pair;
        for (uint32_t i = 0; i < n; i++) {
          for (int c = 0; c < 2; c++) {
            float v = ct->samples[(size_t)i * RECORD_CHANNELS + sp * 2 + c];
            if (v > 1.0f) v = 1.0f;
            if (v < -1.0f) v = -1.0f;
            int16_t s16 = (int16_t)(v * 32767.0f);
            fwrite(&s16, 2, 1, fw);
          }
        }
        fclose(fw);
      }
      snprintf(s->status_text, sizeof(s->status_text), "EXPORTED %.24s", wav_name);
      changed = 1;
    }
  }

  // Math channel toggle: X (OFF -> A-B -> A+B -> M/S)
  if (IsKeyPressed(KEY_X)) {
    s->math_mode = (math_mode_t)((s->math_mode + 1) % MATH_COUNT);
    changed = 1;
  }

  // Interactive cursor mouse dragging inside last_crt
  if (s->show_cursors && s->last_crt.width > 10.0f && s->last_crt.height > 10.0f) {
    Vector2 mp = GetMousePosition();
    int in_crt = (mp.x >= s->last_crt.x && mp.x <= s->last_crt.x + s->last_crt.width &&
                  mp.y >= s->last_crt.y && mp.y <= s->last_crt.y + s->last_crt.height);
    int lbtn = IsMouseButtonDown(MOUSE_BUTTON_LEFT);
    int rbtn = IsMouseButtonDown(MOUSE_BUTTON_RIGHT);
    int hdrag = rbtn || (lbtn && (IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT)));

    if ((lbtn || rbtn) && s->drag_cursor < 0 && in_crt) {
      if (hdrag) {
        float ny = (mp.y - s->last_crt.y) / s->last_crt.height;
        s->drag_cursor = (fabsf(ny - s->cur_y[0]) <= fabsf(ny - s->cur_y[1])) ? 2 : 3;
      } else {
        float nx = (mp.x - s->last_crt.x) / s->last_crt.width;
        s->drag_cursor = (fabsf(nx - s->cur_x[0]) <= fabsf(nx - s->cur_x[1])) ? 0 : 1;
      }
    }
    if (!lbtn && !rbtn) {
      s->drag_cursor = -1;
    } else if (s->drag_cursor >= 0) {
      if (s->drag_cursor < 2) {
        float nx = (mp.x - s->last_crt.x) / s->last_crt.width;
        if (nx < 0.0f) nx = 0.0f;
        if (nx > 1.0f) nx = 1.0f;
        s->cur_x[s->drag_cursor] = nx;
      } else {
        float ny = (mp.y - s->last_crt.y) / s->last_crt.height;
        if (ny < 0.0f) ny = 0.0f;
        if (ny > 1.0f) ny = 1.0f;
        s->cur_y[s->drag_cursor - 2] = ny;
      }
      changed = 1;
    }
  }

  // Reset: R
  if (IsKeyPressed(KEY_R)) {
    for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
      s->pairs[p].volts_per_div = 0.2f;
      s->pairs[p].offset_div    = 0.0f;
      s->pairs[p].ac_coupled    = 0;
    }
    s->time_per_div_s = 0.005f;
    s->trig_level     = 0.0f;
    s->view_offset_frames = 0;
    s->cur_x[0] = 0.25f; s->cur_x[1] = 0.75f;
    s->cur_y[0] = 0.25f; s->cur_y[1] = 0.75f;
    s->view_dirty = 1;
    changed = 1;
  }

  // Quit: Q
  if (IsKeyPressed(KEY_Q)) SetExitKey(KEY_Q);

  return changed;
}

// ---------------------------------------------------------------------------
// Drawing helpers
// ---------------------------------------------------------------------------

static void skope_draw_grid(Rectangle r, int divs_x, int divs_y,
                             float dpi_scale, const skope_theme_t *th) {
  float sx = r.width  / divs_x;
  float sy = r.height / divs_y;

  for (int i = 0; i <= divs_x; i++) {
    float x = r.x + i * sx;
    Color c = (i == divs_x/2) ? th->grid_major : th->grid_minor;
    DrawLine((int)x, (int)r.y, (int)x, (int)(r.y + r.height), c);
  }
  for (int j = 0; j <= divs_y; j++) {
    float y = r.y + j * sy;
    Color c = (j == divs_y/2) ? th->grid_major : th->grid_minor;
    DrawLine((int)r.x, (int)y, (int)(r.x + r.width), (int)y, c);
  }

  float cx = r.x + r.width  / 2.0f;
  float cy = r.y + r.height / 2.0f;
  int   tk = (int)(4 * dpi_scale);
  Color tc = th->grid_tick;

  for (int i = 0; i <= divs_x * 5; i++) {
    float x = r.x + i * (sx / 5.0f);
    int h = (i % 5 == 0) ? tk : (int)(tk * 0.6f);
    DrawLine((int)x, (int)(cy - h), (int)x, (int)(cy + h), tc);
  }
  for (int j = 0; j <= divs_y * 5; j++) {
    float y = r.y + j * (sy / 5.0f);
    int h = (j % 5 == 0) ? tk : (int)(tk * 0.6f);
    DrawLine((int)(cx - h), (int)y, (int)(cx + h), (int)y, tc);
  }
}

// Compute how many frames to display given time/div, sample_rate, and
// available frames in the trace.
static int frames_for_window(skope_t *s, int available) {
  const skope_source_t *psrc = skope_primary_source(s);
  uint32_t rate = psrc->connected && psrc->reader.header
    ? psrc->reader.header->sample_rate : 44100;
  if (!rate) rate = 44100;
  int n = (int)(s->time_per_div_s * 10.0f * (float)rate);
  if (n < 2) n = 2;
  if (n > available) n = available;
  return n;
}

// Compute stereo correlation over count frames for a pair p.
// Returns value in [-1, +1].
static float stereo_correlation(const float *samples, int start,
                                 int count, int p) {
  if (count < 2) return 0.0f;
  double sl = 0, sr = 0, sll = 0, srr = 0, slr = 0;
  int chl = p * 2, chr = p * 2 + 1;
  for (int i = 0; i < count; i++) {
    double l = samples[(size_t)(start + i) * RECORD_CHANNELS + chl];
    double r = samples[(size_t)(start + i) * RECORD_CHANNELS + chr];
    sl  += l;  sr  += r;
    sll += l*l; srr += r*r; slr += l*r;
  }
  double n  = count;
  double ml = sl/n, mr = sr/n;
  double vl = sll/n - ml*ml;
  double vr = srr/n - mr*mr;
  double cv = slr/n - ml*mr;
  double denom = sqrt(vl * vr);
  if (denom < 1e-12) return (vl < 1e-12 && vr < 1e-12) ? 1.0f : 0.0f;
  float rho = (float)(cv / denom);
  if (rho >  1.f) rho =  1.f;
  if (rho < -1.f) rho = -1.f;
  return rho;
}

// Draw a correlation meter bar on the right edge of a band.
// bar_rect: thin vertical strip. rho in [-1,1].
static void draw_corr_meter(Rectangle bar, float rho, Color col) {
  // Recessed background
  DrawRectangleRec(bar, (Color){6, 10, 8, 220});
  // Hair-thin border in pair color at low alpha
  DrawRectangleLinesEx(bar, 1, (Color){col.r, col.g, col.b, 45});

  float cy     = bar.y + bar.height / 2.0f;
  float half   = bar.height / 2.0f;
  float fill_h = fabsf(rho) * half;

  // Positive correlation → P31 green. Negative → amber (danger).
  Color fill_col = rho >= 0
    ? (Color){ 40, 220,  90, 210}   // P31-ish green
    : (Color){230, 140,  20, 210};  // amber warning
  float fill_y = (rho >= 0) ? cy - fill_h : cy;
  DrawRectangle((int)bar.x, (int)fill_y,
                (int)bar.width, (int)fill_h, fill_col);

  // Centre reference tick
  DrawLine((int)bar.x, (int)cy, (int)(bar.x + bar.width), (int)cy,
           (Color){160, 170, 155, 90});
}

// Draw L+R waveforms with stereo-fill into a band rectangle.
//
//   band:       the rectangle for this pair's drawing area
//   samples:    full interleaved trace buffer (start offset already applied)
//   count:      number of frames to draw
//   start:      frame offset into samples[]
//   p:          pair index
//   vpd:        amplitude scale factor (normalised float units per division)
//   offset_div: vertical centre offset in divisions
//   div_h:      pixels per division inside this band
//   alpha:      overall opacity (for persistence layers)
static void skope_compute_pair_stats(const float *samples, int start, int count,
                                     int p, int ac_coupled, uint32_t rate,
                                     float *vpp_out, float *rms_out,
                                     float *dc_out, float *f0_out) {
  sk_signal_stats(samples + (size_t)start * RECORD_CHANNELS, count,
                  RECORD_CHANNELS, p * 2, ac_coupled, (float)rate,
                  vpp_out, rms_out, dc_out, f0_out);
}

static void draw_fft_cell(skope_t *s, const trace_t *t, Rectangle band,
                          int p, float alpha) {
  const skope_source_t *psrc = skope_primary_source(s);
  uint32_t rate = psrc->connected && psrc->reader.header
    ? psrc->reader.header->sample_rate : 44100;
  if (!rate) rate = 44100;

  int nfft = 1024;
  while (nfft > t->frame_count && nfft > 64) nfft >>= 1;
  if (t->frame_count < 64) return;

  sk_cplx_t fft_buf[1024];
  int start = t->frame_count - nfft;
  int ch = p * 2;
  double mean = 0.0;
  for (int i = 0; i < nfft; i++) {
    mean += t->samples[(size_t)(start + i) * RECORD_CHANNELS + ch];
  }
  mean /= (double)nfft;
  for (int i = 0; i < nfft; i++) {
    float v = t->samples[(size_t)(start + i) * RECORD_CHANNELS + ch] - (float)mean;
    fft_buf[i].re = v * sk_hann_window(i, nfft);
    fft_buf[i].im = 0.0f;
  }
  sk_fft_radix2(fft_buf, nfft, 0);

  Color col = color_alpha(kPairColor[p], alpha);
  Color col_fill = pair_color_fill(p, (unsigned char)(45 * alpha));
  float lw = fmaxf(1.8f, 2.2f * s->dpi_y);

  float fmin = 20.0f;
  float fmax = (float)rate * 0.5f;
  if (fmax <= fmin) fmax = 22050.0f;
  float log_min = log10f(fmin), log_max = log10f(fmax);

  // Subtle decade markers (100Hz, 1kHz, 10kHz)
  const float marks[] = {100.0f, 1000.0f, 10000.0f};
  for (int m = 0; m < 3; m++) {
    if (marks[m] > fmin && marks[m] < fmax) {
      float u = (log10f(marks[m]) - log_min) / (log_max - log_min);
      int mx = (int)(band.x + u * band.width);
      DrawLine(mx, (int)band.y, mx, (int)(band.y + band.height), TH(s, grid_major));
    }
  }

  int bins = nfft / 2;
  float prev_x = 0.0f, prev_y = 0.0f;
  int has_prev = 0;
  float bot_y = band.y + band.height;
  for (int px = 0; px < (int)band.width; px += 2) {
    float u = (float)px / fmaxf(1.0f, band.width - 1.0f);
    float freq = powf(10.0f, log_min + u * (log_max - log_min));
    int b = (int)((freq * (float)nfft) / (float)rate + 0.5f);
    if (b < 1) b = 1;
    if (b >= bins) b = bins - 1;
    float mag = sqrtf(fft_buf[b].re * fft_buf[b].re +
                      fft_buf[b].im * fft_buf[b].im) * (2.0f / (float)nfft);
    float db = 20.0f * log10f(mag + 1e-6f);
    if (db < -80.0f) db = -80.0f;
    if (db > 0.0f)   db = 0.0f;
    float norm = (db + 80.0f) / 80.0f;
    float x = band.x + (float)px;
    float y = bot_y - norm * (band.height - 4.0f) - 2.0f;
    if (col_fill.a > 0) {
      DrawLineEx((Vector2){x, bot_y}, (Vector2){x, y}, 2.0f, col_fill);
    }
    if (has_prev) {
      DrawLineEx((Vector2){prev_x, prev_y}, (Vector2){x, y}, lw * 2.5f, color_alpha(col, alpha * 0.25f));
      DrawLineEx((Vector2){prev_x, prev_y}, (Vector2){x, y}, lw, col);
    }
    prev_x = x; prev_y = y;
    has_prev = 1;
  }
}

static void draw_pair_waveforms(Rectangle band,
                                 const float *samples, int start, int count, int win,
                                 int p, float vpd, float offset_div,
                                 int ac_coupled, float div_h, float alpha,
                                 float dpi_scale, float fract_offset) {
  if (win < 2) return;

  int chl = p * 2;
  int chr = p * 2 + 1;
  float dc_l = 0.0f, dc_r = 0.0f;
  if (ac_coupled && count > 0) {
    double sl = 0.0, sr = 0.0;
    for (int i = 0; i < count; i++) {
      sl += samples[(size_t)(start + i) * RECORD_CHANNELS + chl];
      sr += samples[(size_t)(start + i) * RECORD_CHANNELS + chr];
    }
    dc_l = (float)(sl / (double)count);
    dc_r = (float)(sr / (double)count);
  }
  float mid_y = band.y + band.height / 2.0f;
  float off_px = offset_div * div_h;

  Color col_l    = color_alpha(kPairColor[p], alpha);
  Color col_r    = color_alpha(pair_color_r(p), alpha);
  // Fill between L and R: use pair color at low alpha
  Color col_fill = pair_color_fill(p, (unsigned char)(38 * alpha));
  float lw = fmaxf(2.0f, 2.5f * dpi_scale);
  float lw_r = fmaxf(1.5f, lw * 0.72f);

  // We draw filled triangles between successive (x, yL, yR) samples.
  // To avoid per-pixel triangle calls, we use DrawTriangle for each pair
  // of adjacent frames. This gives a solid ribbon where the stereo spread
  // is immediately visible as the ribbon width.
  int n = win;
  if (n > (int)(band.width * 1.5f) && band.width >= 4.0f) {
    // Min/max envelope per 1px column when zoomed out:
    // Use 1px-wide vertical spans (extended vertically by half-stroke) so
    // adjacent columns tile without horizontal overdraw/alpha buildup, and
    // bridge vertical gaps between adjacent columns on fast transients.
    int cols = (int)band.width;
    if (cols < 2) cols = 2;
    float clip_top = band.y, clip_bot = band.y + band.height;
    #define CLIP(y) ((y) < clip_top ? clip_top : (y) > clip_bot ? clip_bot : (y))
    float half_lw   = lw * 0.5f;
    float half_lw_r = lw_r * 0.5f;
    float half_glow = lw * 1.35f;
    float prev_lt = 0.0f, prev_lb = 0.0f;
    float prev_rt = 0.0f, prev_rb = 0.0f;
    int has_prev_col = 0;

    for (int col = 0; col < cols; col++) {
      int i0 = (int)(((int64_t)col * n) / cols);
      int i1 = (int)(((int64_t)(col + 1) * n) / cols);
      if (i1 <= i0) i1 = i0 + 1;
      if (i0 >= count) break;
      if (i1 > count) i1 = count;

      float min_l = 1e9f, max_l = -1e9f;
      float min_r = 1e9f, max_r = -1e9f;
      for (int i = i0; i < i1; i++) {
        float fl = samples[(size_t)(start + i) * RECORD_CHANNELS + chl] - dc_l;
        float fr = samples[(size_t)(start + i) * RECORD_CHANNELS + chr] - dc_r;
        if (fl < min_l) min_l = fl;
        if (fl > max_l) max_l = fl;
        if (fr < min_r) min_r = fr;
        if (fr > max_r) max_r = fr;
      }

      float x = band.x + (float)col + 0.5f;
      float y_l_top = CLIP(mid_y - off_px - (max_l / vpd) * div_h);
      float y_l_bot = CLIP(mid_y - off_px - (min_l / vpd) * div_h);
      float y_r_top = CLIP(mid_y - off_px - (max_r / vpd) * div_h);
      float y_r_bot = CLIP(mid_y - off_px - (min_r / vpd) * div_h);

      if (has_prev_col) {
        if (y_l_top > prev_lb) y_l_top = prev_lb;
        if (y_l_bot < prev_lt) y_l_bot = prev_lt;
        if (y_r_top > prev_rb) y_r_top = prev_rb;
        if (y_r_bot < prev_rt) y_r_bot = prev_rt;
      }
      prev_lt = y_l_top; prev_lb = y_l_bot;
      prev_rt = y_r_top; prev_rb = y_r_bot;
      has_prev_col = 1;

      if (col_fill.a > 0) {
        float ft = fminf(y_l_top, y_r_top);
        float fb = fmaxf(y_l_bot, y_r_bot);
        DrawLineEx((Vector2){x, ft}, (Vector2){x, fb}, 1.0f, col_fill);
      }

      // Glow pass (1px wide, vertically expanded)
      DrawLineEx((Vector2){x, CLIP(y_l_top - half_glow)},
                 (Vector2){x, CLIP(y_l_bot + half_glow)},
                 1.0f, color_alpha(col_l, alpha * 0.28f));
      // Core R first, then bright L on top so mono signals form one solid beam
      DrawLineEx((Vector2){x, CLIP(y_r_top - half_lw_r)},
                 (Vector2){x, CLIP(y_r_bot + half_lw_r)},
                 1.0f, col_r);
      DrawLineEx((Vector2){x, CLIP(y_l_top - half_lw)},
                 (Vector2){x, CLIP(y_l_bot + half_lw)},
                 1.0f, col_l);
    }
    #undef CLIP
    return;
  }

  float clip_top = band.y, clip_bot = band.y + band.height;
  #define CLIP(y) ((y) < clip_top ? clip_top : (y) > clip_bot ? clip_bot : (y))
  float denom = (float)(win > 1 ? win - 1 : 1);

  // Pass 1: stereo ribbon fill
  if (col_fill.a > 0) {
    for (int i = 0; i < n - 1; i++) {
      int s0 = start + i, s1 = start + i + 1;
      float fl0 = (i < count)     ? samples[(size_t)s0 * RECORD_CHANNELS + chl] - dc_l : 0.0f;
      float fr0 = (i < count)     ? samples[(size_t)s0 * RECORD_CHANNELS + chr] - dc_r : 0.0f;
      float fl1 = (i + 1 < count) ? samples[(size_t)s1 * RECORD_CHANNELS + chl] - dc_l : 0.0f;
      float fr1 = (i + 1 < count) ? samples[(size_t)s1 * RECORD_CHANNELS + chr] - dc_r : 0.0f;
      float x0 = band.x + (band.width * ((float)i - fract_offset))       / denom;
      float x1 = band.x + (band.width * ((float)(i + 1) - fract_offset)) / denom;
      float yl0 = CLIP(mid_y - off_px - (fl0 / vpd) * div_h);
      float yr0 = CLIP(mid_y - off_px - (fr0 / vpd) * div_h);
      float yl1 = CLIP(mid_y - off_px - (fl1 / vpd) * div_h);
      float yr1 = CLIP(mid_y - off_px - (fr1 / vpd) * div_h);
      DrawTriangle((Vector2){x0, yl0}, (Vector2){x1, yl1}, (Vector2){x0, yr0}, col_fill);
      DrawTriangle((Vector2){x1, yl1}, (Vector2){x1, yr1}, (Vector2){x0, yr0}, col_fill);
    }
  }

  // Pass 2: phosphor glow (drawn behind core passes so glow never paints over core)
  Color glow_l = color_alpha(col_l, alpha * 0.24f);
  Color glow_r = color_alpha(col_r, alpha * 0.20f);
  for (int i = 0; i < n - 1; i++) {
    int s0 = start + i, s1 = start + i + 1;
    float fl0 = (i < count)     ? samples[(size_t)s0 * RECORD_CHANNELS + chl] - dc_l : 0.0f;
    float fr0 = (i < count)     ? samples[(size_t)s0 * RECORD_CHANNELS + chr] - dc_r : 0.0f;
    float fl1 = (i + 1 < count) ? samples[(size_t)s1 * RECORD_CHANNELS + chl] - dc_l : 0.0f;
    float fr1 = (i + 1 < count) ? samples[(size_t)s1 * RECORD_CHANNELS + chr] - dc_r : 0.0f;
    float x0 = band.x + (band.width * ((float)i - fract_offset))       / denom;
    float x1 = band.x + (band.width * ((float)(i + 1) - fract_offset)) / denom;
    float yl0 = CLIP(mid_y - off_px - (fl0 / vpd) * div_h);
    float yr0 = CLIP(mid_y - off_px - (fr0 / vpd) * div_h);
    float yl1 = CLIP(mid_y - off_px - (fl1 / vpd) * div_h);
    float yr1 = CLIP(mid_y - off_px - (fr1 / vpd) * div_h);
    DrawLineEx((Vector2){x0, yl0}, (Vector2){x1, yl1}, lw * 2.6f, glow_l);
    DrawLineEx((Vector2){x0, yr0}, (Vector2){x1, yr1}, fmaxf(1.5f, lw * 1.9f), glow_r);
  }

  // Pass 3: R core first, then bright L core on top (clean beam when mono,
  // clear L/R separation when stereo)
  float rad_r = lw_r * 0.5f;
  for (int i = 0; i < n - 1; i++) {
    int s0 = start + i, s1 = start + i + 1;
    float fr0 = (i < count)     ? samples[(size_t)s0 * RECORD_CHANNELS + chr] - dc_r : 0.0f;
    float fr1 = (i + 1 < count) ? samples[(size_t)s1 * RECORD_CHANNELS + chr] - dc_r : 0.0f;
    float x0 = band.x + (band.width * ((float)i - fract_offset))       / denom;
    float x1 = band.x + (band.width * ((float)(i + 1) - fract_offset)) / denom;
    float yr0 = CLIP(mid_y - off_px - (fr0 / vpd) * div_h);
    float yr1 = CLIP(mid_y - off_px - (fr1 / vpd) * div_h);
    DrawLineEx((Vector2){x0, yr0}, (Vector2){x1, yr1}, lw_r, col_r);
    if (i > 0) DrawCircleV((Vector2){x0, yr0}, rad_r, col_r);
  }

  float rad_l = lw * 0.5f;
  for (int i = 0; i < n - 1; i++) {
    int s0 = start + i, s1 = start + i + 1;
    float fl0 = (i < count)     ? samples[(size_t)s0 * RECORD_CHANNELS + chl] - dc_l : 0.0f;
    float fl1 = (i + 1 < count) ? samples[(size_t)s1 * RECORD_CHANNELS + chl] - dc_l : 0.0f;
    float x0 = band.x + (band.width * ((float)i - fract_offset))       / denom;
    float x1 = band.x + (band.width * ((float)(i + 1) - fract_offset)) / denom;
    float yl0 = CLIP(mid_y - off_px - (fl0 / vpd) * div_h);
    float yl1 = CLIP(mid_y - off_px - (fl1 / vpd) * div_h);
    DrawLineEx((Vector2){x0, yl0}, (Vector2){x1, yl1}, lw, col_l);
    if (i > 0) DrawCircleV((Vector2){x0, yl0}, rad_l, col_l);
  }
  #undef CLIP
}

// tek_text / tek_measure — draw and measure text using the selected scope
// readout font. The wrappers keep layout code independent of the current
// rendering mode.
static void tek_text(const char *txt, int x, int y, int size, Color col) {
  (void)size; // most callers pass g_hd_cell_h; keep the API stable.
  if (g_text_mode == TEXT_ATARI) {
    avf_text(txt, x, y, g_hd_cell_h, col);
  } else {
    hd_draw(g_hd_font, txt, x, y, col);
  }
}

static int tek_measure(const char *txt) {
  if (g_text_mode == TEXT_ATARI) return avf_measure(txt, g_hd_cell_h);
  return hd_measure(g_hd_font, txt);
}

// Small filled right-pointing triangle — Tek-style channel marker on left edge.
// tip_x, mid_y: the rightmost point (tip) of the triangle.
static void tek_channel_marker(float tip_x, float mid_y, float size, Color col) {
  float h = size;
  float w = size * 0.8f;
  DrawTriangle(
    (Vector2){tip_x,     mid_y},
    (Vector2){tip_x - w, mid_y - h/2},
    (Vector2){tip_x - w, mid_y + h/2},
    col);
}

static void skope_draw_stacked(skope_t *s, const trace_t *t,
                                Rectangle plot, float alpha) {
  if (!t->valid || t->frame_count < 2) return;

  int active = 0;
  for (int p = 0; p < SKOPE_NUM_PAIRS; p++) if (s->pairs[p].enabled) active++;
  int has_math = (s->math_mode != MATH_OFF && active >= 1);
  if (has_math) active++;
  if (!active) return;

  const skope_source_t *psrc = skope_primary_source(s);
  uint32_t rate = psrc->connected && psrc->reader.header
    ? psrc->reader.header->sample_rate : 44100;

  int win = frames_for_window(s, t->frame_count);
  int start;
  if (s->trig_mode != TRIG_AUTO || t->trig_idx > 0) {
      start = t->trig_idx - (int)(0.2f * win);
  } else {
      start = t->frame_count / 3 - (int)(0.2f * win);
  }
  if (start < 0) start = 0;
  int count = win;
  if (start + count > t->frame_count) count = t->frame_count - start;

  float corr_bar_w = 12 * s->dpi_x;
  float usable_w   = plot.width - corr_bar_w - 2;
  float band_h     = plot.height / (float)active;
  float div_h      = band_h / 8.0f;

  int band_idx = 0;
  for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
    if (!s->pairs[p].enabled) continue;

    float band_y = plot.y + band_idx * band_h;

    // Band separator — thin, Tek grid-line style (not a glowing green bar)
    if (band_idx > 0)
      DrawLine((int)plot.x, (int)band_y,
               (int)(plot.x + plot.width), (int)band_y,
               TH(s, grid_major));

    Rectangle band = {plot.x, band_y, usable_w, band_h};

    float vpd = s->pairs[p].volts_per_div;
    if (s->pairs[p].viz_mode == VIZ_TIME) {
      if (s->show_grid) skope_draw_grid(band, 10, 8, s->dpi_y, s->theme);
      draw_pair_waveforms(band, t->samples, start, count, win,
                          p, vpd, s->pairs[p].offset_div,
                          s->pairs[p].ac_coupled,
                          div_h, alpha, s->dpi_y, t->trig_fract);
    } else if (s->pairs[p].viz_mode == VIZ_FFT) {
      if (s->show_grid) skope_draw_grid(band, 10, 4, s->dpi_y, s->theme);
      draw_fft_cell(s, t, band, p, alpha);
    } else {
      if (s->show_grid) skope_draw_grid(band, 8, 8, s->dpi_y, s->theme);
      float rot = (s->pairs[p].viz_mode == VIZ_XY_ROT) ? (float)GetTime() * 1.5f : 0.0f;
      draw_lissajous_cell(s, t, band, p, alpha, rot);
    }

    // --- Band labels and readout (Tek-style) --------------------------------
    // All spacing uses g_hd_cell_h (actual rendered glyph height) and
    // g_hd_cell_w (actual rendered glyph width). The fsz param to tek_text
    // is ignored; using it for layout was the source of all stacking bugs.

    int fh = g_hd_cell_h;   // actual rendered text height
    int fw = g_hd_cell_w;   // actual rendered character width

    Color lcol = color_alpha(kPairColor[p], alpha);
    Color rcol = color_alpha(pair_color_r(p), alpha);

    float mkr_sz = (float)(fh);
    int row0_y = (int)(band_y + 2);
    const char *pname = skope_pair_name(s, p);
    int left_x = (int)(plot.x + (s->pairs[p].viz_mode == VIZ_TIME ? mkr_sz + fw : 2));
    int lbl_w = tek_measure(pname);

    if (s->pairs[p].viz_mode == VIZ_TIME) {
      float dc_y = band_y + band_h / 2.0f - s->pairs[p].offset_div * div_h;
      dc_y = fmaxf(band_y + 2, fminf(band_y + band_h - 2, dc_y));
      tek_channel_marker(plot.x + mkr_sz + 2, dc_y, mkr_sz, lcol);
    }
    tek_text(pname, left_x, row0_y, fh, lcol);

    // Scale annotation — right-aligned in usable_w, progressively shortened on narrow bands
    char scale_str[32] = "";
    float dbfs = (vpd > 0.0f) ? 20.0f * log10f(vpd) : -99.0f;
    if (dbfs < -99.0f) dbfs = -99.0f;
    float track_db = skope_pair_db(s, p);
    int left_min_end = left_x + lbl_w + fw;
    int right_limit = (int)(band.x + usable_w - fw);
    int avail_scale = right_limit - left_min_end;

    const char *scale_candidates[2] = {NULL, NULL};
    char scale_full[32], scale_short[32];
    if (isfinite(track_db)) {
      snprintf(scale_full,  sizeof(scale_full),  "VOL%+.0fdB %.2f/D", track_db, vpd);
      snprintf(scale_short, sizeof(scale_short), "%+.0fdB %.2f/D",    track_db, vpd);
    } else {
      snprintf(scale_full,  sizeof(scale_full),  "%.2f/D(%.0fdB)", vpd, dbfs);
      snprintf(scale_short, sizeof(scale_short), "%.2f/D", vpd);
    }
    scale_candidates[0] = scale_full;
    scale_candidates[1] = scale_short;

    int vw = 0;
    for (int ci = 0; ci < 2; ci++) {
      int cw = tek_measure(scale_candidates[ci]);
      if (cw <= avail_scale) {
        snprintf(scale_str, sizeof(scale_str), "%s", scale_candidates[ci]);
        vw = cw;
        break;
      }
    }
    int scale_x = right_limit - vw;
    if (scale_str[0]) {
      tek_text(scale_str, scale_x, row0_y, fh, color_alpha(TH(s, p31_mid), alpha));
    } else {
      scale_x = right_limit;
    }

    // L / R / AC badges — only draw what fits before the scale annotation
    if (s->pairs[p].viz_mode == VIZ_TIME) {
      int leg_x = left_x + lbl_w + fw;
      if (leg_x + fw * 3 + fw <= scale_x) {
        tek_text("L", leg_x,          row0_y, fh, lcol);
        tek_text("R", leg_x + fw * 2, row0_y, fh, rcol);
        leg_x += fw * 4;
      }
      if (s->pairs[p].ac_coupled && leg_x + fw * 2 + fw <= scale_x) {
        tek_text("AC", leg_x, row0_y, fh, TH(s, amber));
      }
    }

    // Row 1: correlation value — only if band is tall AND wide enough
    if (s->pairs[p].viz_mode == VIZ_TIME &&
        band_h >= (float)(fh * 2 + 8) &&
        usable_w >= (float)(fw * 18)) {
      int row1_y = row0_y + fh + 2;
      float corr = stereo_correlation(t->samples, start, count, p);
      char corr_str[24];
      snprintf(corr_str, sizeof(corr_str), "RHO %.2f", corr);
      Color corr_col = corr >= 0.7f
        ? color_alpha(TH(s, p31_bright), alpha)
        : corr >= 0.0f
          ? color_alpha(TH(s, amber), alpha)
          : color_alpha((Color){220, 80, 60, 255}, alpha);
      tek_text(corr_str, left_x, row1_y, fh, corr_col);
    }

    // Correlation meter bar on the right edge
    float corr2 = stereo_correlation(t->samples, start, count, p);
    Rectangle cbar = {plot.x + usable_w + 2, band_y + 2,
                      corr_bar_w - 2, band_h - 4};
    draw_corr_meter(cbar, corr2, kPairColor[p]);

    // Selected pair highlight:
    //   1. Faint full-width tint across the entire band (like a Tek cursor band)
    //   2. A solid 3px left-edge bar in the pair color
    //   3. A ">SEL" label replacing the normal pair name brightness
    if (p == s->selected_pair) {
      // Tinted band — pair color at very low alpha, covers the full band
      Color hl = color_alpha(kPairColor[p], 0.07f);
      DrawRectangle((int)plot.x, (int)band_y,
                    (int)(plot.width), (int)band_h, hl);
      // Solid left-edge bar: 4px, bright pair color
      DrawRectangle((int)plot.x, (int)band_y,
                    4, (int)band_h,
                    color_alpha(kPairColor[p], 0.85f));
      // Right-edge hairline to frame the selection
      DrawLine((int)(plot.x + plot.width - 1), (int)band_y,
               (int)(plot.x + plot.width - 1), (int)(band_y + band_h),
               color_alpha(kPairColor[p], 0.35f));
    }

    // Trigger indicator on the trigger pair
    if (p == s->trig_pair && s->trig_mode != TRIG_AUTO) {
      float mid_y2 = band_y + band_h / 2.0f;
      float ty = mid_y2 - s->pairs[p].offset_div * div_h
                        - (s->trig_level / vpd) * div_h;
      if (ty >= band_y && ty <= band_y + band_h) {
        for (float x = plot.x; x < plot.x + usable_w; x += 10.f)
          DrawLine((int)x, (int)ty, (int)(x+5), (int)ty, TH(s, amber));
        const char *arrow = s->trig_edge == EDGE_RISING ? "T/" : "T\\";
        // Place label just above the trigger line; use g_hd_cell_h for offset
        tek_text(arrow,
                 (int)(plot.x + mkr_sz + fw),
                 (int)(ty - g_hd_cell_h - 1),
                 g_hd_cell_h, TH(s, amber));
      }
    }

    band_idx++;
    (void)rate;
  }

  if (has_math) {
    float band_y = plot.y + band_idx * band_h;
    float div_h  = band_h / 8.0f;
    DrawLine((int)plot.x, (int)band_y, (int)(plot.x + plot.width), (int)band_y, TH(s, grid_major));
    Rectangle band = {plot.x, band_y, usable_w, band_h};
    if (s->show_grid) skope_draw_grid(band, 10, 8, s->dpi_y, s->theme);

    float vpd = s->pairs[0].volts_per_div;
    float mid_y = band.y + band.height / 2.0f;
    float clip_top = band.y, clip_bot = band.y + band.height;
    float lw = fmaxf(2.0f, 2.3f * s->dpi_y);
    Color mcol = color_alpha(TH(s, amber), alpha);

    int prev_ok = 0;
    float px = 0.0f, py = 0.0f;
    int step = win > (int)band.width ? (win / (int)band.width) : 1;
    if (step < 1) step = 1;
    for (int i = 0; i < count; i += step) {
      int idx = start + i;
      float l0 = t->samples[(size_t)idx * RECORD_CHANNELS + 0];
      float r0 = t->samples[(size_t)idx * RECORD_CHANNELS + 1];
      float l1 = t->samples[(size_t)idx * RECORD_CHANNELS + 2];
      float mv = 0.0f;
      if (s->math_mode == MATH_SUB)      mv = l0 - l1;
      else if (s->math_mode == MATH_ADD) mv = l0 + l1;
      else                               mv = (l0 - r0) * 0.5f;
      float x = band.x + (band.width * (float)i) / (float)(win > 1 ? win - 1 : 1);
      float y = mid_y - (mv / vpd) * div_h;
      if (y < clip_top) y = clip_top;
      if (y > clip_bot) y = clip_bot;
      if (prev_ok) {
        DrawLineEx((Vector2){px, py}, (Vector2){x, y}, lw * 2.5f, color_alpha(mcol, alpha * 0.25f));
        DrawLineEx((Vector2){px, py}, (Vector2){x, y}, lw, mcol);
      }
      px = x; py = y; prev_ok = 1;
    }

    const char *mlabel = s->math_mode == MATH_SUB ? "MATH:A-B"
                       : s->math_mode == MATH_ADD ? "MATH:A+B"
                       : "MATH:(L-R)/2";
    tek_text(mlabel, (int)(plot.x + g_hd_cell_w), (int)(band_y + 2), g_hd_cell_h, mcol);
  }
}

// ---------------------------------------------------------------------------
// OVERLAY view
// ---------------------------------------------------------------------------

static void skope_draw_overlay(skope_t *s, const trace_t *t,
                                Rectangle plot, float alpha) {
  if (!t->valid || t->frame_count < 2) return;

  int win   = frames_for_window(s, t->frame_count);
  int start;
  if (s->trig_mode != TRIG_AUTO || t->trig_idx > 0) {
      start = t->trig_idx - (int)(0.2f * win);
  } else {
      start = t->frame_count / 3 - (int)(0.2f * win);
  }
  if (start < 0) start = 0;
  int count = win;
  if (start + count > t->frame_count) count = t->frame_count - start;

  float div_h = plot.height / 8.0f;

  for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
    if (!s->pairs[p].enabled) continue;
    float vpd = s->pairs[p].volts_per_div;
    if (vpd < 1e-5f) vpd = 1e-5f;
    if (s->pairs[p].viz_mode == VIZ_TIME) {
      draw_pair_waveforms(plot, t->samples, start, count, win,
                          p, vpd, s->pairs[p].offset_div,
                          s->pairs[p].ac_coupled,
                          div_h, alpha, s->dpi_y, t->trig_fract);
    } else if (s->pairs[p].viz_mode == VIZ_FFT) {
      draw_fft_cell(s, t, plot, p, alpha);
    } else {
      float rot = (s->pairs[p].viz_mode == VIZ_XY_ROT) ? (float)GetTime() * 1.5f : 0.0f;
      draw_lissajous_cell(s, t, plot, p, alpha, rot);
    }
  }

  // Trigger line — amber dashed horizontal + edge marker
  if (s->trig_mode != TRIG_AUTO && s->pairs[s->trig_pair].enabled) {
    int p = s->trig_pair;
    float div_h2 = plot.height / 8.0f;
    float mid_y  = plot.y + plot.height / 2.0f;
    float ty = mid_y
      - s->pairs[p].offset_div * div_h2
      - (s->trig_level / s->pairs[p].volts_per_div) * div_h2;
    for (float x = plot.x; x < plot.x + plot.width; x += 10.f)
      DrawLine((int)x, (int)ty, (int)(x+5), (int)ty, TH(s, amber));
    const char *arr = s->trig_edge == EDGE_RISING ? "T/" : "T\\";
    tek_text(arr, (int)(plot.x + g_hd_cell_w),
             (int)(ty - g_hd_cell_h - 1),
             g_hd_cell_h, TH(s, amber));
  }
}

// ---------------------------------------------------------------------------
// LISSAJOUS view
// ---------------------------------------------------------------------------

// Draw one X-Y phase plot for pair p into cell.
static void draw_lissajous_cell(skope_t *s, const trace_t *t,
                                 Rectangle cell, int p, float alpha, float rot) {
  int win   = frames_for_window(s, t->frame_count);
  int start;
  if (s->trig_mode != TRIG_AUTO || t->trig_idx > 0) {
      start = t->trig_idx - (int)(0.2f * win);
  } else {
      start = t->frame_count / 3 - (int)(0.2f * win);
  }
  if (start < 0) start = 0;
  int count = win;
  if (start + count > t->frame_count) count = t->frame_count - start;
  if (win < 2) return;

  int chl = p * 2, chr = p * 2 + 1;
  float vpd = s->pairs[p].volts_per_div;
  if (vpd < 1e-5f) vpd = 1e-5f;
  float scale = (cell.width < cell.height ? cell.width : cell.height) / 2.0f
                / vpd;
  float cx = cell.x + cell.width  / 2.0f;
  float cy = cell.y + cell.height / 2.0f;

  float rc = cosf(rot), rs = sinf(rot);

  Color col  = color_alpha(kPairColor[p], alpha * 0.85f);
  Color dotc = color_alpha(kPairColor[p], alpha);
  float lw   = fmaxf(1.6f, 2.0f * s->dpi_y);

  Vector2 prev = {0}; int hp = 0;
  for (int i = 0; i < count; i++) {
    int si = start + i;
    float l = t->samples[(size_t)si * RECORD_CHANNELS + chl];
    float r = t->samples[(size_t)si * RECORD_CHANNELS + chr];
    float rl = l * rc - r * rs;
    float rr = l * rs + r * rc;
    Vector2 cur = {cx + rl * scale, cy - rr * scale};
    // Clip to cell
    float cl = cell.x, cr2 = cell.x+cell.width;
    float ct = cell.y, cb  = cell.y+cell.height;
    if (cur.x<cl||cur.x>cr2||cur.y<ct||cur.y>cb) { hp=0; continue; }
    if (hp) {
      DrawLineEx(prev, cur, lw * 2.4f, color_alpha(col, alpha * 0.22f));
      DrawLineEx(prev, cur, lw, col);
    }
    prev = cur; hp = 1;
  }

  // Most recent dot
  if (count > 0) {
    int si = start + count - 1;
    float l = t->samples[(size_t)si * RECORD_CHANNELS + chl];
    float r = t->samples[(size_t)si * RECORD_CHANNELS + chr];
    float rl = l * rc - r * rs;
    float rr = l * rs + r * rc;
    Vector2 dot = {cx + rl * scale, cy - rr * scale};
    DrawCircleV(dot, 2.5f * s->dpi_x, dotc);
  }

  // Axes — faint grid-line color, not glowing
  DrawLine((int)cell.x, (int)cy, (int)(cell.x+cell.width), (int)cy,
           TH(s, grid_major));
  DrawLine((int)cx, (int)cell.y, (int)cx, (int)(cell.y+cell.height),
           TH(s, grid_major));

  // 45° reference lines (mono = diagonal, anti-phase = anti-diagonal)
  float half = (cell.width < cell.height ? cell.width : cell.height) / 2.0f;
  DrawLine((int)(cx-half),(int)(cy-half),(int)(cx+half),(int)(cy+half),
           (Color){TH(s, grid_major).r, TH(s, grid_major).g, TH(s, grid_major).b, 35});
  DrawLine((int)(cx-half),(int)(cy+half),(int)(cx+half),(int)(cy-half),
           (Color){TH(s, grid_major).r, TH(s, grid_major).g, TH(s, grid_major).b, 20});

  // Correlation readout — bottom-left of cell
  float corr = stereo_correlation(t->samples, start, count, p);
  char cs[20]; snprintf(cs, sizeof(cs), "RHO %.2f", corr);
  Color ccol = corr >= 0.7f
    ? TH(s, p31_bright)
    : corr >= 0.0f
      ? TH(s, amber)
      : (Color){220, 70, 50, 255};
  tek_text(cs,
           (int)(cell.x + g_hd_cell_w),
           (int)(cell.y + cell.height - g_hd_cell_h - 3),
           g_hd_cell_h, ccol);

}



static void skope_draw_grid_layout(skope_t *s, const trace_t *t, Rectangle plot, float alpha) {
  if (!t->valid || t->frame_count < 2) return;

  int win   = frames_for_window(s, t->frame_count);
  int start;
  if (s->trig_mode != TRIG_AUTO || t->trig_idx > 0) {
      start = t->trig_idx - (int)(0.2f * win);
  } else {
      start = t->frame_count / 3 - (int)(0.2f * win);
  }
  if (start < 0) start = 0;
  int count = win;
  if (start + count > t->frame_count) count = t->frame_count - start;

  int active = 0;
  for (int p = 0; p < SKOPE_NUM_PAIRS; p++) if (s->pairs[p].enabled) active++;
  int has_math = (s->math_mode != MATH_OFF && active >= 1);
  if (has_math) active++;
  if (!active) return;

  int cols = active <= 2 ? active : (active <= 4 ? 2 : 3);
  int rows = (active + cols - 1) / cols;

  float cell_w = plot.width  / (float)cols;
  float cell_h = plot.height / (float)rows;
  float cell_sz = cell_w < cell_h ? cell_w : cell_h;

  float grid_w = cell_sz * cols;
  float grid_h = cell_sz * rows;
  float ox = plot.x + (plot.width  - grid_w) / 2.0f;
  float oy = plot.y + (plot.height - grid_h) / 2.0f;

  int col = 0, row = 0;
  for (int p = 0; p < SKOPE_NUM_PAIRS; p++) {
    if (!s->pairs[p].enabled) continue;

    float pad = 4.0f * s->dpi_x;
    Rectangle cell = {
      ox + col * cell_sz + pad,
      oy + row * cell_sz + pad,
      cell_sz - pad * 2,
      cell_sz - pad * 2
    };

    DrawRectangleRec(cell, TH(s, crt_bg));
    Color border_col = (Color){kPairColor[p].r, kPairColor[p].g,
                                kPairColor[p].b, 55};
    DrawRectangleLinesEx(cell, 1, border_col);

    float vpd = s->pairs[p].volts_per_div;
    if (s->pairs[p].viz_mode == VIZ_TIME) {
      if (s->show_grid) skope_draw_grid(cell, 10, 8, s->dpi_y, s->theme);
      float div_h = cell.height / 8.0f;
      draw_pair_waveforms(cell, t->samples, start, count, win,
                          p, vpd, s->pairs[p].offset_div,
                          s->pairs[p].ac_coupled,
                          div_h, alpha, s->dpi_y, t->trig_fract);
    } else if (s->pairs[p].viz_mode == VIZ_FFT) {
      if (s->show_grid) skope_draw_grid(cell, 10, 4, s->dpi_y, s->theme);
      draw_fft_cell(s, t, cell, p, alpha);
    } else {
      if (s->show_grid) skope_draw_grid(cell, 8, 8, s->dpi_y, s->theme);
      float rot = (s->pairs[p].viz_mode == VIZ_XY_ROT) ? (float)GetTime() * 1.5f : 0.0f;
      draw_lissajous_cell(s, t, cell, p, alpha, rot);
    }

    // Name and scale in corner (omit scale if cell is too narrow)
    int fh = g_hd_cell_h;
    Color lcol = color_alpha(kPairColor[p], alpha);
    int row0_y = (int)(cell.y + 2);
    const char *pname = skope_pair_name(s, p);
    tek_text(pname, (int)(cell.x + 2), row0_y, fh, lcol);

    char scale_str[32];
    snprintf(scale_str, sizeof(scale_str), "%.2f/D", vpd);
    int vw = tek_measure(scale_str);
    if (tek_measure(pname) + vw + g_hd_cell_w + 4 <= (int)cell.width) {
      tek_text(scale_str, (int)(cell.x + cell.width - vw - 2), row0_y, fh,
               color_alpha(TH(s, p31_mid), alpha));
    }

    col++;
    if (col >= cols) { col = 0; row++; }
  }
}

// ---------------------------------------------------------------------------
// Master draw
// ---------------------------------------------------------------------------

static const char *view_name(view_mode_t v) {
  switch(v) {
    case VIEW_STACKED:       return "STACKED";
    case VIEW_OVERLAY:       return "OVERLAY";
    case VIEW_GRID:          return "GRID";
    default: return "?";
  }
}

static void skope_hud_layout(const skope_t *s, int sw, int sh,
                             int *out_hud_h, int *out_show_row2, int *out_btn_hints) {
  (void)sw;
  int gap = 3;
  int compact_h = (sh < (int)(440.0f * s->dpi_y));
  int medium_h  = (sh < (int)(560.0f * s->dpi_y));
  int show_row2 = !compact_h;
  int btn_hints = !compact_h && !medium_h;
  int btn_row_h = btn_hints ? (g_hd_cell_h * 2 + 6) : (g_hd_cell_h + 6);
  int status_rows = show_row2 ? 2 : 1;
  int h = s->show_hud
    ? (g_hd_cell_h + gap) * status_rows + btn_row_h + gap * (status_rows + 1) + 2
    : 0;
  if (out_hud_h)     *out_hud_h = h;
  if (out_show_row2) *out_show_row2 = show_row2;
  if (out_btn_hints) *out_btn_hints = btn_hints;
}

static void skope_draw(skope_t *s) {
  int sw = GetScreenWidth(), sh = GetScreenHeight();
  g_text_mode = s->text_mode;   // sync once per frame for tek_text/tek_measure

  // -------------------------------------------------------------------------
  // Layout: bezel border + CRT area + HUD panel at the bottom
  //
  //   ┌─────────────────── bezel ──────────────────────────────┐
  //   │  ┌─────────────────── CRT ───────────────────────────┐ │
  //   │  │                                                    │ │
  //   │  └────────────────────────────────────────────────────┘ │
  //   │  ┌─────────────────── HUD ───────────────────────────┐ │
  //   │  │ softkey row                                        │ │
  //   │  └────────────────────────────────────────────────────┘ │
  //   └────────────────────────────────────────────────────────┘
  //
  // Bezel padding (scales with DPI, tightens on compact windows)
  // -------------------------------------------------------------------------

  float bpad_x = (sw < (int)(680.0f * s->dpi_x) ? 12.0f : 22.0f) * s->dpi_x;
  float bpad_t = (sh < (int)(440.0f * s->dpi_y) ? 38.0f : 48.0f) * s->dpi_y;
  float bpad_b = (sh < (int)(440.0f * s->dpi_y) ?  4.0f :  8.0f) * s->dpi_y;
  int hud_h = 0;
  skope_hud_layout(s, sw, sh, &hud_h, NULL, NULL);

  // CRT rectangle (inside bezel, above HUD)
  Rectangle crt = {
    bpad_x,
    bpad_t,
    (float)sw - bpad_x * 2.0f,
    (float)sh - bpad_t - bpad_b - (float)hud_h
  };

  // -------------------------------------------------------------------------
  // Fill the whole window with bezel color first
  // -------------------------------------------------------------------------
  ClearBackground(TH(s, bezel));

  // Brand name in the top-left of the bezel — "octetta · skope" (compact: "skope")
  // Centre of the bezel title row holds source/rate status if space permits.
  // Right side holds mode + armed/hold indicators.
  {
    int bx0 = (int)bpad_x;
    int by0 = (int)((bpad_t - g_hd_cell_h) / 2);  // vertically centred in bezel strip
    if (by0 < 1) by0 = 1;
    int compact_w = (sw < (int)(640.0f * s->dpi_x));
    int tiny_w    = (sw < (int)(520.0f * s->dpi_x));

    // Left: brand
    int left_end = bx0;
    if (tiny_w) {
      tek_text("skope", bx0, by0, g_hd_cell_h, TH(s, p31_mid));
      left_end = bx0 + tek_measure("skope");
    } else {
      tek_text("octetta", bx0, by0, g_hd_cell_h, TH(s, p31_mid));
      int tw = tek_measure("octetta");
      DrawCircle(bx0 + tw + g_hd_cell_w, by0 + g_hd_cell_h / 2,
                 2.0f * s->dpi_x, TH(s, p31_dim));
      tek_text("skope", bx0 + tw + g_hd_cell_w * 2, by0, g_hd_cell_h,
               (Color){TH(s,p31_dim).r, TH(s,p31_dim).g, TH(s,p31_dim).b, 160});
      left_end = bx0 + tw + g_hd_cell_w * 2 + tek_measure("skope");
    }

    // Right: armed/hold status (+ theme indicator when wide enough)
    char right[48] = "";
    const char *theme_lbl = compact_w ? "" : (s->dark_mode ? "DARK" : "LITE");
    if (s->trig_mode == TRIG_SINGLE) {
      if (theme_lbl[0])
        snprintf(right, sizeof(right), "%s  %s", s->armed ? "ARMED" : "HELD", theme_lbl);
      else
        snprintf(right, sizeof(right), "%s", s->armed ? "ARMED" : "HELD");
    } else if (s->paused) {
      if (theme_lbl[0])
        snprintf(right, sizeof(right), "HOLD  %s", theme_lbl);
      else
        snprintf(right, sizeof(right), "HOLD");
    } else if (theme_lbl[0]) {
      snprintf(right, sizeof(right), "%s", theme_lbl);
    }
    int rw = right[0] ? tek_measure(right) : 0;
    int right_x = (int)((float)sw - bpad_x - rw);
    if (right[0]) {
      Color rc = (!s->armed && s->trig_mode == TRIG_SINGLE) || s->paused
        ? TH(s, amber) : TH(s, p31_dim);
      tek_text(right, right_x, by0, g_hd_cell_h, rc);
    }

    // Centre: source name + sample rate (only when connected and non-overlapping)
    if (s->connected) {
      const skope_source_t *psrc = skope_primary_source(s);
      uint32_t rate = psrc->reader.header ? psrc->reader.header->sample_rate : 0;
      char c_full[64], c_short[32];
      if (s->num_sources > 1) {
        int conn_cnt = 0;
        for (int i = 0; i < s->num_sources; i++) if (s->sources[i].connected) conn_cnt++;
        snprintf(c_full,  sizeof(c_full),  "%d/%d SRCS  %uHz", conn_cnt, s->num_sources, rate);
        snprintf(c_short, sizeof(c_short), "%dSRC %uHz", conn_cnt, rate);
      } else {
        snprintf(c_full,  sizeof(c_full),  "%.20s  %uHz", psrc->reader.name, rate);
        snprintf(c_short, sizeof(c_short), "%uHz", rate);
      }
      const char *c_pick = NULL;
      int cw_full = tek_measure(c_full);
      int cw_short = tek_measure(c_short);
      int avail_c = right_x - left_end - g_hd_cell_w * 4;
      if (cw_full <= avail_c && !compact_w) c_pick = c_full;
      else if (cw_short <= avail_c)        c_pick = c_short;
      if (c_pick) {
        int cw = tek_measure(c_pick);
        int cx = sw / 2 - cw / 2;
        if (cx < left_end + g_hd_cell_w * 2) cx = left_end + g_hd_cell_w * 2;
        if (cx + cw + g_hd_cell_w * 2 <= right_x) {
          tek_text(c_pick, cx, by0, g_hd_cell_h, TH(s, p31_dim));
        }
      }
    }
  }

  skope_draw_buffer_overview(s, (Rectangle){
    bpad_x,
    bpad_t - 18.0f * s->dpi_y,
    (float)sw - bpad_x * 2.0f,
    10.0f * s->dpi_y
  });

  // -------------------------------------------------------------------------
  // CRT face
  // The CRT is visually distinct from the bezel through:
  //   1. Different fill color (darker in dark mode, lighter in light mode)
  //   2. A visible 2px inset border that reads as a screen edge
  //   3. An inner bevel for depth
  // -------------------------------------------------------------------------
  DrawRectangleRec(crt, TH(s, crt_bg));

  // CRT border — a proper visible outline so the screen reads as a panel.
  // Two pixels wide; outer pixel is the bezel color blended, inner is brighter.
  DrawRectangleLinesEx(crt, 2.0f,
    (Color){ TH(s,p31_dim).r/2, TH(s,p31_dim).g/2, TH(s,p31_dim).b/2, 200 });
  // Inner highlight line (top + left only) for the CRT-behind-glass look
  DrawLine((int)(crt.x+2), (int)(crt.y+2),
           (int)(crt.x + crt.width - 2), (int)(crt.y+2),
           (Color){100, 110, 95, 60});
  DrawLine((int)(crt.x+2), (int)(crt.y+2),
           (int)(crt.x+2), (int)(crt.y + crt.height - 2),
           (Color){90, 100, 85, 50});

  // -------------------------------------------------------------------------
  // Grid
  // -------------------------------------------------------------------------
  if (s->show_grid && s->view_mode == VIEW_OVERLAY)
    skope_draw_grid(crt, 10, 8, s->dpi_y, s->theme);

  // -------------------------------------------------------------------------
  // Waveforms / Lissajous
  // -------------------------------------------------------------------------
  if (!s->connected) {
    // Waiting message — centered, P31 dim green
    const char *msg = "WAITING FOR SOURCE...";
    int fsz = (int)(16 * s->dpi_y);
    int tw  = tek_measure(msg);
    tek_text(msg,
             (int)(crt.x + crt.width  / 2 - tw / 2),
             (int)(crt.y + crt.height / 2 - fsz / 2),
             fsz, TH(s, p31_dim));
    // Source name below
    int fsz2 = (int)(11 * s->dpi_y);
    char src[160];
    snprintf(src, sizeof(src), "SOURCE: %s", s->name);
    int tw2 = tek_measure(src);
    tek_text(src,
             (int)(crt.x + crt.width / 2 - tw2 / 2),
             (int)(crt.y + crt.height / 2 + fsz + 6),
             fsz2, TH(s, p31_dim));
  } else {
    // Persistence layers
    if (s->persistence && s->history_count > 1) {
      double now = skope_now();
      for (int back = s->history_count - 1; back >= 1; back--) {
        int idx = (s->history_head - back + SKOPE_TRACE_HISTORY * 4)
                  % SKOPE_TRACE_HISTORY;
        trace_t *ht = &s->history[idx];
        if (!ht->valid) continue;
        double age = now - ht->captured_at;
        if (age > s->persist_s) continue;
        float a = (1.0f - (float)(age / s->persist_s)) * 0.4f;
        if (a < 0.02f) continue;
        if      (s->view_mode == VIEW_STACKED)   skope_draw_stacked(s, ht, crt, a);
        else if (s->view_mode == VIEW_OVERLAY)   skope_draw_overlay(s, ht, crt, a);

      }
    }
    // Current trace
    if (s->history_head >= 0) {
      trace_t *ct = &s->history[s->history_head];
      if      (s->view_mode == VIEW_STACKED)   skope_draw_stacked(s, ct, crt, 1.0f);
      else if (s->view_mode == VIEW_OVERLAY)   skope_draw_overlay(s, ct, crt, 1.0f);
      else if (s->view_mode == VIEW_GRID)      skope_draw_grid_layout(s, ct, crt, 1.0f);

    }
  }

  // -------------------------------------------------------------------------
  // CRT vignette — only in dark mode. Light mode has a pale background and
  // black-gradient corners would look wrong. Four gradient rectangles,
  // each ~5% of the CRT dimension wide/tall.
  // -------------------------------------------------------------------------
  s->last_crt = crt;
  if (s->dark_mode) {
    int vw = (int)(crt.width  * 0.05f);
    int vh = (int)(crt.height * 0.05f);
    DrawRectangleGradientH((int)crt.x, (int)crt.y,
                           vw, (int)crt.height,
                           (Color){0,0,0,55}, (Color){0,0,0,0});
    DrawRectangleGradientH((int)(crt.x + crt.width - vw), (int)crt.y,
                           vw, (int)crt.height,
                           (Color){0,0,0,0}, (Color){0,0,0,55});
    DrawRectangleGradientV((int)crt.x, (int)crt.y,
                           (int)crt.width, vh,
                           (Color){0,0,0,40}, (Color){0,0,0,0});
    DrawRectangleGradientV((int)crt.x, (int)(crt.y + crt.height - vh),
                           (int)crt.width, vh,
                           (Color){0,0,0,0}, (Color){0,0,0,40});
  }

  // -------------------------------------------------------------------------
  // On-CRT readout — time/div bottom-right, progressive stats bottom-left
  // -------------------------------------------------------------------------
  if (s->connected) {
    int margin = g_hd_cell_w;
    char tdiv[24];
    int tight_crt = (crt.width < 340.0f * s->dpi_x);
    if (s->time_per_div_s >= 0.001f)
      snprintf(tdiv, sizeof(tdiv), tight_crt ? "%.3Gms/D" : "%.3Gms/DIV",
               s->time_per_div_s * 1000.f);
    else
      snprintf(tdiv, sizeof(tdiv), tight_crt ? "%.0Fus/D" : "%.0Fus/DIV",
               s->time_per_div_s * 1e6f);
    int tw = tek_measure(tdiv);
    tek_text(tdiv,
             (int)(crt.x + crt.width  - tw - margin),
             (int)(crt.y + crt.height - g_hd_cell_h - margin),
             g_hd_cell_h, TH(s, p31_mid));

    // Live measurements on selected pair (bottom-left of CRT, adaptive verbosity)
    if (s->show_meas && s->history_head >= 0) {
      trace_t *ct = &s->history[s->history_head];
      const skope_source_t *psrc = skope_primary_source(s);
      uint32_t rate = psrc->connected && psrc->reader.header
        ? psrc->reader.header->sample_rate : 44100;
      int win = frames_for_window(s, ct->frame_count);
      int start = (s->trig_mode != TRIG_AUTO || ct->trig_idx > 0)
        ? ct->trig_idx - (int)(0.2f * win)
        : ct->frame_count / 3 - (int)(0.2f * win);
      if (start < 0) start = 0;
      int count = win;
      if (start + count > ct->frame_count) count = ct->frame_count - start;

      float vpp = 0.0f, rms = 0.0f, dc = 0.0f, f0 = 0.0f;
      skope_compute_pair_stats(ct->samples, start, count, s->selected_pair,
                               s->pairs[s->selected_pair].ac_coupled,
                               rate, &vpp, &rms, &dc, &f0);
      char m_full[96], m_med[64], m_short[40], m_min[24];
      if (f0 >= 10.0f) {
        snprintf(m_full,  sizeof(m_full),  "Vpp:%.3f RMS:%.3f DC:%+.3f f0:%.1fHz", vpp, rms, dc, f0);
        snprintf(m_med,   sizeof(m_med),   "Vpp:%.2f RMS:%.2f f0:%.0fHz", vpp, rms, f0);
        snprintf(m_short, sizeof(m_short), "Vpp:%.2f f0:%.0fHz", vpp, f0);
      } else {
        snprintf(m_full,  sizeof(m_full),  "Vpp:%.3f RMS:%.3f DC:%+.3f f0:--", vpp, rms, dc);
        snprintf(m_med,   sizeof(m_med),   "Vpp:%.2f RMS:%.2f f0:--", vpp, rms);
        snprintf(m_short, sizeof(m_short), "Vpp:%.2f", vpp);
      }
      snprintf(m_min, sizeof(m_min), "Vpp:%.2f", vpp);

      int avail_meas = (int)crt.width - tw - margin * 2 - g_hd_cell_w * 2;
      const char *tiers[] = { m_full, m_med, m_short, m_min };
      const char *chosen = NULL;
      for (int ti = 0; ti < 4; ti++) {
        if (tek_measure(tiers[ti]) <= avail_meas) {
          chosen = tiers[ti];
          break;
        }
      }
      if (chosen) {
        tek_text(chosen, (int)(crt.x + margin),
                 (int)(crt.y + crt.height - g_hd_cell_h - margin),
                 g_hd_cell_h, TH(s, p31_mid));
      }
    }

    // Interactive time & voltage cursors
    if (s->show_cursors) {
      Color cur_col = TH(s, amber);
      Color cur_dim = (Color){cur_col.r, cur_col.g, cur_col.b, 160};
      float x1 = crt.x + s->cur_x[0] * crt.width;
      float x2 = crt.x + s->cur_x[1] * crt.width;
      float y1 = crt.y + s->cur_y[0] * crt.height;
      float y2 = crt.y + s->cur_y[1] * crt.height;
      DrawLine((int)x1, (int)crt.y, (int)x1, (int)(crt.y + crt.height), cur_dim);
      DrawLine((int)x2, (int)crt.y, (int)x2, (int)(crt.y + crt.height), cur_dim);
      DrawLine((int)crt.x, (int)y1, (int)(crt.x + crt.width), (int)y1, cur_dim);
      DrawLine((int)crt.x, (int)y2, (int)(crt.x + crt.width), (int)y2, cur_dim);

      float dt_s = fabsf(s->cur_x[1] - s->cur_x[0]) * (s->time_per_div_s * 10.0f);
      float df_hz = (dt_s > 1e-6f) ? (1.0f / dt_s) : 0.0f;
      float dv = fabsf(s->cur_y[1] - s->cur_y[0]) *
                 (s->pairs[s->selected_pair].volts_per_div * 8.0f);
      char c_full[80], c_short[48];
      if (dt_s >= 0.001f) {
        snprintf(c_full,  sizeof(c_full),  "dt:%.2fms (%.1fHz) dV:%.3f", dt_s * 1000.0f, df_hz, dv);
        snprintf(c_short, sizeof(c_short), "dt:%.2fms dV:%.2f", dt_s * 1000.0f, dv);
      } else {
        snprintf(c_full,  sizeof(c_full),  "dt:%.0fus (%.1fHz) dV:%.3f", dt_s * 1e6f, df_hz, dv);
        snprintf(c_short, sizeof(c_short), "dt:%.0fus dV:%.2f", dt_s * 1e6f, dv);
      }
      const char *cbuf = (tek_measure(c_full) <= (int)crt.width - margin * 2) ? c_full : c_short;
      int cw = tek_measure(cbuf);
      if (cw <= (int)crt.width - margin * 2) {
        tek_text(cbuf, (int)(crt.x + crt.width - cw - margin),
                 (int)(crt.y + margin), g_hd_cell_h, cur_col);
      }
    }
  }

  // -------------------------------------------------------------------------
  // HUD
  // -------------------------------------------------------------------------
  if (s->show_hud)
    skope_draw_hud(s, (float)(sh - hud_h - (int)bpad_b), (float)hud_h);

  // Help overlay
  if (s->show_help) skope_draw_help(s);
}

static void skope_draw_buffer_overview(skope_t *s, Rectangle r) {
  Color frame = TH(s, p31_dim);
  Color dim = (Color){frame.r, frame.g, frame.b, 70};
  Color fill = TH(s, btn_active);

  DrawLineEx((Vector2){r.x, r.y + r.height / 2.0f},
             (Vector2){r.x + r.width, r.y + r.height / 2.0f},
             fmaxf(1.0f, s->dpi_y), dim);
  DrawLineEx((Vector2){r.x, r.y},
             (Vector2){r.x, r.y + r.height},
             fmaxf(1.0f, s->dpi_y), frame);
  DrawLineEx((Vector2){r.x + r.width, r.y},
             (Vector2){r.x + r.width, r.y + r.height},
             fmaxf(1.0f, s->dpi_y), frame);

  const skope_source_t *psrc = skope_primary_source(s);
  if (!s->connected || !psrc->reader.header || s->history_head < 0) return;

  uint64_t wf = shm_load64(&psrc->reader.header->write_frame);
  uint32_t capacity = psrc->reader.header->capacity_frames;
  uint32_t available = wf < capacity ? (uint32_t)wf : capacity;
  if (available < 2) return;

  uint64_t oldest = wf - available;
  trace_t *t = &s->history[s->history_head];
  uint64_t vis0 = t->first_frame;
  uint64_t vis1 = t->first_frame + (uint64_t)t->frame_count;
  if (vis0 < oldest) vis0 = oldest;
  if (vis1 > wf) vis1 = wf;
  if (vis1 <= vis0) return;

  float denom = (float)(wf - oldest);
  if (denom < 1.0f) denom = 1.0f;
  float x0 = r.x + ((float)(vis0 - oldest) / denom) * r.width;
  float x1 = r.x + ((float)(vis1 - oldest) / denom) * r.width;
  if (x1 - x0 < 3.0f * s->dpi_x) x1 = x0 + 3.0f * s->dpi_x;
  if (x1 > r.x + r.width) x1 = r.x + r.width;

  Rectangle win = {x0, r.y, x1 - x0, r.height};
  DrawRectangleRec(win, (Color){fill.r, fill.g, fill.b, 90});
  DrawRectangleLinesEx(win, fmaxf(1.0f, s->dpi_y), fill);
}

// ---------------------------------------------------------------------------
// HUD
// ---------------------------------------------------------------------------

static void skope_draw_hud(skope_t *s, float hud_y, float hud_h) {
  int sw  = GetScreenWidth();
  int sh  = GetScreenHeight();
  int fh  = g_hd_cell_h;   // one text row height (fixed, no dpi guessing)
  int fw  = g_hd_cell_w;
  int pad = (sw < (int)(680.0f * s->dpi_x)) ? fw : fw * 2;
  int gap = 3;              // pixel gap between rows

  int show_row2 = 1, want_btn_hints = 1;
  skope_hud_layout(s, sw, sh, NULL, &show_row2, &want_btn_hints);

  // -------------------------------------------------------------------------
  // Panel background + separator
  // -------------------------------------------------------------------------
  DrawRectangle(0, (int)hud_y, sw, (int)hud_h, TH(s, hud_bg));
  DrawLine(0, (int)hud_y, sw, (int)hud_y, TH(s, hud_sep));

  // Work top-down from hud_y+gap
  int y = (int)hud_y + gap;

  // -------------------------------------------------------------------------
  // Row 1: pair chips (right) + adaptive source status (left)
  // -------------------------------------------------------------------------
  {
    // Pair chips — right-aligned on the same row; track leftmost X
    int chip_x = sw - pad;
    int chip_pad = (sw < (int)(540.0f * s->dpi_x)) ? (fw / 2) : fw;
    for (int p = SKOPE_NUM_PAIRS - 1; p >= 0; p--) {
      const char *pname = skope_pair_name(s, p);
      int label_w = tek_measure(pname);
      int cw = label_w + chip_pad * 2;
      chip_x -= cw + 2;

      Color lc = s->pairs[p].enabled
        ? kPairColor[p]
        : (Color){kPairColor[p].r/4, kPairColor[p].g/4,
                  kPairColor[p].b/4, 100};

      // Chip box
      DrawRectangle(chip_x, y, cw, fh + 2, TH(s, bezel_inner));
      Color border = (p == s->selected_pair)
        ? TH(s, btn_active) : lc;
      float bthick = (p == s->selected_pair) ? 1.5f : 1.0f;
      DrawRectangleLinesEx(
        (Rectangle){(float)chip_x,(float)y,(float)cw,(float)(fh+2)},
        bthick, border);
      tek_text(pname, chip_x + chip_pad, y + 1, fh, lc);

      if (!s->pairs[p].enabled) {
        DrawLine(chip_x + 1, y + fh/2, chip_x + cw - 2, y + fh/2,
                 (Color){lc.r, lc.g, lc.b, 80});
      }
    }

    int avail_l1 = chip_x - pad - fw * 2;
    const skope_source_t *psrc = skope_primary_source(s);
    if (s->connected && psrc->reader.header) {
      uint32_t rate = psrc->reader.header->sample_rate;
      uint32_t cap  = psrc->reader.header->capacity_frames;
      uint64_t wf   = shm_load64(&psrc->reader.header->write_frame);
      char l_full[128], l_med[80], l_short[48], l_min[24];
      if (s->status_text[0]) {
        snprintf(l_full,  sizeof(l_full),  "MSG: %s", s->status_text);
        snprintf(l_med,   sizeof(l_med),   "%s",      s->status_text);
        snprintf(l_short, sizeof(l_short), "%.16s",   s->status_text);
        snprintf(l_min,   sizeof(l_min),   "%.8s",    s->status_text);
      } else if (s->num_sources > 1) {
        snprintf(l_full,  sizeof(l_full),  "SRCS:%.24s %uHz", s->name, rate);
        snprintf(l_med,   sizeof(l_med),   "SRCS:%.12s %uHz", s->name, rate);
        snprintf(l_short, sizeof(l_short), "%dSRC %uHz", s->num_sources, rate);
        snprintf(l_min,   sizeof(l_min),   "%uHz", rate);
      } else {
        snprintf(l_full,  sizeof(l_full),  "SRC:%.12s %uHz BUF%.1fs FRM%" PRIu64,
                 psrc->reader.name, rate,
                 (double)cap / (rate ? rate : 1), wf);
        snprintf(l_med,   sizeof(l_med),   "%.12s %uHz BUF%.1fs",
                 psrc->reader.name, rate, (double)cap / (rate ? rate : 1));
        snprintf(l_short, sizeof(l_short), "%.10s %uHz", psrc->reader.name, rate);
        snprintf(l_min,   sizeof(l_min),   "%uHz", rate);
      }
      const char *tiers[] = { l_full, l_med, l_short, l_min };
      for (int ti = 0; ti < 4; ti++) {
        if (tek_measure(tiers[ti]) <= avail_l1) {
          tek_text(tiers[ti], pad, y, fh, TH(s, p31_mid));
          break;
        }
      }
    } else {
      char l_full[80], l_med[48], l_min[16];
      snprintf(l_full, sizeof(l_full), "SRC:%.24s  DISCONNECTED", s->name);
      snprintf(l_med,  sizeof(l_med),  "%.14s OFFLINE", s->name);
      snprintf(l_min,  sizeof(l_min),  "OFFLINE");
      const char *tiers[] = { l_full, l_med, l_min };
      for (int ti = 0; ti < 3; ti++) {
        if (tek_measure(tiers[ti]) <= avail_l1) {
          tek_text(tiers[ti], pad, y, fh, TH(s, amber_dim));
          break;
        }
      }
    }
  }
  y += fh + gap + 2;

  // -------------------------------------------------------------------------
  // Row 2: trigger + view status (progressive compaction; omitted on compact height)
  // -------------------------------------------------------------------------
  if (show_row2) {
    const char *tmode = s->trig_mode == TRIG_AUTO   ? "AUTO"
                      : s->trig_mode == TRIG_NORMAL ? "NORM"
                      : s->trig_mode == TRIG_SINGLE ? "SNGL"
                      : "EVNT";
    const char *tedge = s->trig_edge == EDGE_RISING ? "/" : "\\";
    char tdiv[16];
    if (s->time_per_div_s >= 0.001f)
      snprintf(tdiv, sizeof(tdiv), "%.3Gms/D", s->time_per_div_s * 1000.f);
    else
      snprintf(tdiv, sizeof(tdiv), "%.0Fus/D", s->time_per_div_s * 1e6f);

    char r2_full[160], r2_med[112], r2_short[80], r2_min[48];
    snprintf(r2_full, sizeof(r2_full),
             "TRIG:%s%s(%s) SRC:%s LVL:%+.2f  %s T:%s  SEL:[%s]  %s",
             tmode, tedge, s->trig_independent ? "IND" : "LNK",
             skope_pair_name(s, s->trig_pair), s->trig_level,
             view_name(s->view_mode), tdiv,
             skope_pair_name(s, s->selected_pair),
             s->persistence ? "PRST:ON" : "PRST:OFF");
    snprintf(r2_med, sizeof(r2_med),
             "TRG:%s%s %s %+.2f  %s %s  [%s]",
             tmode, tedge, skope_pair_name(s, s->trig_pair), s->trig_level,
             view_name(s->view_mode), tdiv,
             skope_pair_name(s, s->selected_pair));
    snprintf(r2_short, sizeof(r2_short),
             "%s%s %s %+.2f  %s %s",
             tmode, tedge, skope_pair_name(s, s->trig_pair), s->trig_level,
             view_name(s->view_mode), tdiv);
    snprintf(r2_min, sizeof(r2_min),
             "%s%s %s  %s",
             tmode, tedge, skope_pair_name(s, s->trig_pair), tdiv);

    int avail_r2 = sw - pad * 2;
    const char *tiers[] = { r2_full, r2_med, r2_short, r2_min };
    for (int ti = 0; ti < 4; ti++) {
      if (tek_measure(tiers[ti]) <= avail_r2) {
        tek_text(tiers[ti], pad, y, fh, TH(s, p31_dim));
        break;
      }
    }
    y += fh + gap + 4;
  }

  // -------------------------------------------------------------------------
  // Row 3: softkey buttons — sized to fit remaining HUD space cleanly
  // -------------------------------------------------------------------------
  typedef struct { const char *label; const char *short_label; const char *key; int active; } sk_t;
  const char *tmode_str = s->trig_mode == TRIG_AUTO   ? "AUTO"
                        : s->trig_mode == TRIG_NORMAL ? "NORM"
                        : s->trig_mode == TRIG_SINGLE ? "SNGL"
                        : "EVNT";
  const char *tmode_short = s->trig_mode == TRIG_AUTO   ? "AUT"
                          : s->trig_mode == TRIG_NORMAL ? "NRM"
                          : s->trig_mode == TRIG_SINGLE ? "SGL"
                          : "EVN";
  const char *view_str  = s->pairs[s->selected_pair].viz_mode == VIZ_TIME ? "TIME"
                        : s->pairs[s->selected_pair].viz_mode == VIZ_XY ? "X-Y"
                        : s->pairs[s->selected_pair].viz_mode == VIZ_XY_ROT ? "X-Y*"
                        : "FFT";
  const char *view_short = s->pairs[s->selected_pair].viz_mode == VIZ_TIME ? "TIM"
                         : s->pairs[s->selected_pair].viz_mode == VIZ_XY ? "XY"
                         : s->pairs[s->selected_pair].viz_mode == VIZ_XY_ROT ? "XY*"
                         : "FFT";
  const char *txt_lbl   = text_mode_name(s->text_mode);

  sk_t keys[] = {
    { tmode_str,                              tmode_short, "T",   1               },
    { s->trig_edge==EDGE_RISING ? "RISE":"FALL", s->trig_edge==EDGE_RISING ? "RIS":"FAL", "E", 1 },
    { view_str,                               view_short,  "V",   1               },
    { "PRST",                                 "PRS",       "P",   s->persistence  },
    { s->paused ? "HOLD" : "RUN",             s->paused ? "HLD" : "RUN", "SPC", s->paused },
    { "GRID",                                 "GRD",       "G",   s->show_grid    },
    { s->dark_mode ? "DARK" : "LITE",         s->dark_mode ? "DRK" : "LIT", "L", 0 },
    { txt_lbl,                                txt_lbl,     "K",   s->text_mode != TEXT_LCD },
    { "RESET",                                "RST",       "R",   0               },
    { "HELP",                                 "?",         "/",   s->show_help    },
  };
  int nkeys = (int)(sizeof(keys)/sizeof(keys[0]));

  int btn_area_h = (int)hud_h - (y - (int)hud_y) - gap;
  if (btn_area_h < fh + 4) btn_area_h = fh + 4;
  int btn_h = btn_area_h;
  int btn_y = y;
  int total_w = sw - pad * 2;
  int btn_w = total_w / nkeys;
  int bx = pad;

  for (int i = 0; i < nkeys; i++) {
    Color outline = keys[i].active ? TH(s, btn_active) : TH(s, btn_outline);
    Color text_c  = keys[i].active ? TH(s, p31_bright) : TH(s, p31_mid);
    int inner_w = btn_w - 2;

    DrawRectangle(bx, btn_y, inner_w, btn_h, TH(s, bezel_inner));
    DrawRectangleLinesEx(
      (Rectangle){(float)bx,(float)btn_y,(float)inner_w,(float)btn_h},
      keys[i].active ? 1.5f : 1.0f, outline);

    const char *lbl = keys[i].label;
    int lw = tek_measure(lbl);
    if (lw > inner_w - 4) {
      lbl = keys[i].short_label;
      lw = tek_measure(lbl);
      if (lw > inner_w - 2) {
        lbl = keys[i].key;
        lw = tek_measure(lbl);
      }
    }
    int label_x = bx + inner_w / 2 - lw / 2;

    int have_hint = want_btn_hints && (btn_h >= fh * 2 + 6) &&
                    (tek_measure(keys[i].key) <= inner_w - 4);
    if (have_hint) {
      // Two rows: label in upper half, key hint in lower half
      int label_y = btn_y + (btn_h / 2 - fh) / 2;              // centered in top half
      int hint_y  = btn_y + btn_h / 2 + (btn_h / 2 - fh) / 2; // centered in bottom half
      if (label_y < btn_y + 2) label_y = btn_y + 2;
      tek_text(lbl, label_x, label_y, fh, text_c);
      // Separator between label and hint
      DrawLine(bx + 2, btn_y + btn_h / 2,
               bx + btn_w - 4, btn_y + btn_h / 2,
               (Color){outline.r/3, outline.g/3, outline.b/3, 180});
      int hw = tek_measure(keys[i].key);
      Color hint_c = (Color){outline.r/2, outline.g/2, outline.b/2, 220};
      tek_text(keys[i].key, bx + inner_w / 2 - hw / 2, hint_y, fh, hint_c);
    } else {
      // Single row: vertically center the label
      int label_y = btn_y + (btn_h - fh) / 2;
      if (label_y < btn_y) label_y = btn_y;
      tek_text(lbl, label_x, label_y, fh, text_c);
    }

    bx += btn_w;
  }
}

// ---------------------------------------------------------------------------
// Help overlay
// ---------------------------------------------------------------------------

static void skope_draw_help(skope_t *s) {
  int sw = GetScreenWidth(), sh = GetScreenHeight();
  int fh = g_hd_cell_h;
  int fw = g_hd_cell_w;
  int lh = fh + 2;   // line height

  static const char *col_a[] = {
    "-- CHANNELS --",
    "0-4    TOGGLE TRACK",
    "[ / ]  SELECT PAIR",
    "+/-    VERT SCALE",
    ",.     VERT POSITION",
    "",
    "-- TRIGGER --",
    "T      MODE AUTO/NORM/SNGL/EVNT",
    "E      EDGE RISE/FALL",
    "I      TRIG IND/LNK",
    "F1-F5  TRIG SOURCE",
    "UP/DN  TRIG LEVEL",
    "A      REARM SINGLE",
    "H      HOLDOFF +1ms",
  };
  static const char *col_b[] = {
    "-- TIMEBASE --",
    "LT/RT  TIME/DIV",
    "S+LT   SCROLL OLDER",
    "S+RT   SCROLL NEWER",
    "",
    "-- DISPLAY --",
    "V      VIEW TIME/XY/FFT",
    "U      AC/DC COUPLE",
    "C      CURSORS (DRAG)",
    "M      MEASUREMENTS",
    "S      SCREENSHOT PNG",
    "W      EXPORT CSV+WAV",
    "X      MATH A-B/A+B/L-R",
    "P      PHOSPHOR PERSIST",
    "SPC    PAUSE / RUN",
    "G      GRID",
    "D      HUD",
    "L      LIGHT/DARK",
    "K      LCD/ATARI",
    "R      RESET",
    "/      THIS HELP",
    "Q      QUIT",
  };

  int na = (int)(sizeof(col_a)/sizeof(col_a[0]));
  int nb = (int)(sizeof(col_b)/sizeof(col_b[0]));
  int nrows = na > nb ? na : nb;

  // Measure the widest line in each column to size it correctly
  int max_a = 0, max_b = 0;
  for (int i = 0; i < na; i++) {
    int w = tek_measure(col_a[i]); if (w > max_a) max_a = w;
  }
  for (int i = 0; i < nb; i++) {
    int w = tek_measure(col_b[i]); if (w > max_b) max_b = w;
  }

  int col_gap = fw * 4;   // gap between columns
  int margin  = fw * 2;   // inner margin
  int title_h = fh + 6;

  int bw = margin + max_a + col_gap + max_b + margin;
  int bh = title_h + lh * nrows + margin;

  // Clamp to window with a small border
  int bord = 8;
  if (bw > sw - bord*2) bw = sw - bord*2;
  if (bh > sh - bord*2) bh = sh - bord*2;

  int bx = sw/2 - bw/2;
  int by = sh/2 - bh/2;
  if (bx < bord) bx = bord;
  if (by < bord) by = bord;

  // Background — use CRT bg color so it looks like a screen overlay
  DrawRectangle(bx, by, bw, bh, TH(s, crt_bg));
  DrawRectangleLinesEx((Rectangle){(float)bx,(float)by,(float)bw,(float)bh},
                       1.5f, TH(s, p31_mid));

  // Title
  const char *title = "SKOPE  KEYS";
  int tw = tek_measure(title);
  tek_text(title, bx + bw/2 - tw/2, by + 4, fh, TH(s, p31_bright));
  DrawLine(bx + margin, by + title_h,
           bx + bw - margin, by + title_h, TH(s, hud_sep));

  // Column divider
  int div_x = bx + margin + max_a + col_gap/2;
  DrawLine(div_x, by + title_h + 2, div_x, by + bh - 4, TH(s, hud_sep));

  // Column content
  int row_y = by + title_h + 3;
  int ax  = bx + margin;
  int bxc = div_x + col_gap/2;

  for (int i = 0; i < na; i++) {
    Color c = (col_a[i][0] == '-')
      ? TH(s, amber) : TH(s, p31_dim);
    tek_text(col_a[i], ax, row_y + i * lh, fh, c);
  }
  for (int i = 0; i < nb; i++) {
    Color c = (col_b[i][0] == '-')
      ? TH(s, amber) : TH(s, p31_dim);
    tek_text(col_b[i], bxc, row_y + i * lh, fh, c);
  }
}
