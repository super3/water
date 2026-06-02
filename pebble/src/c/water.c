#include <pebble.h>
#include "water_core.h"

// ---------------------------------------------------------------------------
// TapSip — Pebble watchapp with an offline-tolerant sync layer.
//
// The watch keeps a small persistent queue of pending "add a glass" ops. Each
// op has a unique, monotonic seq and the timestamp it was logged. The displayed
// total updates optimistically; ops are flushed to the phone one at a time and
// removed from the queue only once the phone ACKs them. This means logs made
// while the phone is locked / out of range are never lost and the ring never
// reverts — it just syncs when the phone becomes reachable again.
//
// UI follows the native three-button convention from the stock Pebble apps:
//   - ActionBarLayer on the right edge maps icons to the buttons —
//     UP = add a drink (+), SELECT = options (...), DOWN = undo (−).
//   - The ring and readout center over the full height to the left of the
//     action bar; the big total sits over a "/ <goal> oz" sub-label inside the
//     progress ring, which turns green when the goal is reached.
//   - A small sync dot in the top-left shows while ops are pending.
// SELECT opens an options menu (drink size, daily goal, sync now).
//
// All of that queue/total/ring logic lives in water_core.{c,h} as pure,
// host-testable functions over a WaterState. This file owns the side effects:
// persistence, AppMessage, the retry timer, and the UI.
// ---------------------------------------------------------------------------

#define RETRY_MS 10000

// Persistent-storage keys.
#define PK_LOCAL_TOTAL    1
#define PK_GOAL           2
#define PK_NEXT_SEQ       3
#define PK_QUEUE          4  // blob: s_state.queue_len PendingAdd records
#define PK_QUEUE_LEN      5
#define PK_QUEUE_SCHEMA   6  // layout version of the PK_QUEUE blob (see QUEUE_SCHEMA)
#define PK_DRINK          7  // configured per-tap drink size (oz)
#define PK_GOAL_DIRTY     8  // 1 while a watch-side goal change awaits phone confirm
#define PK_TODAY_DAY      9  // serial day the persisted local_total belongs to
#define PK_HISTORY        10 // blob: s_state.history_len DayRecord records
#define PK_HISTORY_LEN    11

// Bump whenever the on-disk PendingAdd layout changes (size or field order). An
// install persisted under an older schema has its queue dropped on load rather
// than reinterpreting a stale blob as the new struct (which would surface as
// bogus seqs/amounts). The scalar keys above are plain ints and stay stable.
#define QUEUE_SCHEMA 1

static Window *s_window;
static Layer *s_ring_layer;
static Layer *s_sync_layer;        // small dot shown while ops are pending
static TextLayer *s_amount_layer;  // big total (number only)
static TextLayer *s_sub_layer;     // "/ <goal> oz" under the total
static ActionBarLayer *s_action_bar;
static GBitmap *s_icon_plus, *s_icon_more, *s_icon_minus;

// Options menu (pushed on SELECT).
static Window *s_options_window;
static MenuLayer *s_menu_layer;
static char s_drink_sub[16];
static char s_goal_sub[16];
static char s_hist_sub[20];

// History view (pushed from the options menu): 7-day chart + streak.
static Window *s_history_window;
static Layer *s_history_layer;
static char s_hist_streak_buf[24];

static WaterState s_state;

static AppTimer *s_retry_timer;
static char s_amount_buf[16];
static char s_sub_buf[16];

static void try_flush(void);
static void send_request_sync(void);
static void redraw(void);

// ---------------------------------------------------------------------------
// Persistence
// ---------------------------------------------------------------------------

static void save_queue(void) {
  persist_write_int(PK_QUEUE_SCHEMA, QUEUE_SCHEMA);
  persist_write_int(PK_QUEUE_LEN, s_state.queue_len);
  if (s_state.queue_len > 0) {
    persist_write_data(PK_QUEUE, s_state.queue, s_state.queue_len * sizeof(PendingAdd));
  }
}

static void save_history(void) {
  persist_write_int(PK_HISTORY_LEN, s_state.history_len);
  if (s_state.history_len > 0) {
    persist_write_data(PK_HISTORY, s_state.history, s_state.history_len * sizeof(DayRecord));
  }
}

static void load_state(void) {
  water_init(&s_state);
  s_state.local_total = persist_exists(PK_LOCAL_TOTAL) ? persist_read_int(PK_LOCAL_TOTAL) : 0;
  s_state.goal_oz = persist_exists(PK_GOAL) ? persist_read_int(PK_GOAL) : DEFAULT_GOAL_OZ;
  s_state.goal_dirty = persist_exists(PK_GOAL_DIRTY) ? (persist_read_int(PK_GOAL_DIRTY) != 0) : false;
  s_state.drink_oz = persist_exists(PK_DRINK) ? persist_read_int(PK_DRINK) : GLASS_OZ;
  // Seed the seq from the clock on first run so it keeps increasing across
  // reinstalls (the phone dedupes by a high-water mark).
  s_state.next_seq = persist_exists(PK_NEXT_SEQ) ? (uint32_t)persist_read_int(PK_NEXT_SEQ)
                                                 : (uint32_t)time(NULL);
  persist_write_int(PK_NEXT_SEQ, (int)s_state.next_seq);

  // Only trust the persisted queue blob if it was written under the current
  // schema; otherwise drop it (its layout may not match the current PendingAdd).
  int schema = persist_exists(PK_QUEUE_SCHEMA) ? persist_read_int(PK_QUEUE_SCHEMA) : 0;
  if (schema == QUEUE_SCHEMA) {
    s_state.queue_len = persist_exists(PK_QUEUE_LEN) ? persist_read_int(PK_QUEUE_LEN) : 0;
    water_clamp_queue(&s_state);
    if (s_state.queue_len > 0) {
      persist_read_data(PK_QUEUE, s_state.queue, s_state.queue_len * sizeof(PendingAdd));
    }
  } else if (persist_exists(PK_QUEUE_LEN) || persist_exists(PK_QUEUE)) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "queue schema %d != %d — dropping persisted queue",
            schema, QUEUE_SCHEMA);
    s_state.queue_len = 0;
  }

  s_state.today_day = persist_exists(PK_TODAY_DAY) ? persist_read_int(PK_TODAY_DAY) : 0;
  s_state.history_len = persist_exists(PK_HISTORY_LEN) ? persist_read_int(PK_HISTORY_LEN) : 0;
  water_clamp_history(&s_state);
  if (s_state.history_len > 0) {
    persist_read_data(PK_HISTORY, s_state.history, s_state.history_len * sizeof(DayRecord));
  }
}

// Roll over to the current local day. On a new day this archives yesterday and
// resets today to 0; on first run it just records today. Persists only when
// something actually changed so the 10s timer isn't hammering flash.
static void maybe_rollover(void) {
  time_t now = time(NULL);
  struct tm *lt = localtime(&now);
  int32_t today = water_day_serial(lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday);

  int32_t prev = s_state.today_day;
  if (water_rollover(&s_state, today)) {
    persist_write_int(PK_TODAY_DAY, (int)s_state.today_day);
    persist_write_int(PK_LOCAL_TOTAL, s_state.local_total);
    save_history();
    redraw();
  } else if (prev != s_state.today_day) {
    persist_write_int(PK_TODAY_DAY, (int)s_state.today_day);  // first run / clock back
  }
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

static bool goal_reached(void) {
  return s_state.goal_oz > 0 && s_state.local_total >= s_state.goal_oz;
}

static void redraw(void) {
  snprintf(s_amount_buf, sizeof(s_amount_buf), "%d", s_state.local_total);
  if (s_amount_layer) text_layer_set_text(s_amount_layer, s_amount_buf);

  snprintf(s_sub_buf, sizeof(s_sub_buf), "/ %d oz", s_state.goal_oz);
  if (s_sub_layer) text_layer_set_text(s_sub_layer, s_sub_buf);

  if (s_sync_layer) layer_mark_dirty(s_sync_layer);
  if (s_ring_layer) layer_mark_dirty(s_ring_layer);
}

static void ring_update_proc(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);
  int32_t thickness = 12;

  // Centered square so the ring is a true circle in the content area.
  int16_t side = (bounds.size.w < bounds.size.h ? bounds.size.w : bounds.size.h) - 8;
  GRect square = GRect((bounds.size.w - side) / 2, (bounds.size.h - side) / 2, side, side);

  int32_t end_angle = water_ring_end_angle(&s_state, TRIG_MAX_ANGLE);

  // Track.
  graphics_context_set_fill_color(ctx, PBL_IF_COLOR_ELSE(GColorDarkGray, GColorBlack));
  graphics_fill_radial(ctx, square, GOvalScaleModeFitCircle, thickness, 0, TRIG_MAX_ANGLE);

  // Progress arc — turns green once the goal is hit.
  GColor fill = goal_reached() ? PBL_IF_COLOR_ELSE(GColorIslamicGreen, GColorWhite)
                               : PBL_IF_COLOR_ELSE(GColorVividCerulean, GColorWhite);
  graphics_context_set_fill_color(ctx, fill);
  graphics_fill_radial(ctx, square, GOvalScaleModeFitCircle, thickness, 0, end_angle);
}

static void sync_update_proc(Layer *layer, GContext *ctx) {
  if (s_state.queue_len == 0 && !s_state.inflight) return;  // nothing pending
  GRect b = layer_get_bounds(layer);
  graphics_context_set_fill_color(ctx, PBL_IF_COLOR_ELSE(GColorOrange, GColorBlack));
  graphics_fill_circle(ctx, GPoint(b.size.w / 2, b.size.h / 2), 4);
}

// ---------------------------------------------------------------------------
// AppMessage — outbound
// ---------------------------------------------------------------------------

// Send the front queue op. Removed from the queue only when the phone ACKs it
// (outbox_sent). One in-flight message at a time.
static void try_flush(void) {
  PendingAdd op;
  if (!water_peek_flush(&s_state, &op)) return;

  DictionaryIterator *out;
  AppMessageResult begin = app_message_outbox_begin(&out);
  if (begin != APP_MSG_OK) {
    APP_LOG(APP_LOG_LEVEL_WARNING, "flush: outbox_begin failed (%d), %d queued",
            begin, s_state.queue_len);
    return;
  }

  dict_write_int32(out, MESSAGE_KEY_LogOz, op.amount);
  dict_write_int32(out, MESSAGE_KEY_WatchSeq, (int32_t)op.seq);
  dict_write_int32(out, MESSAGE_KEY_LogTs, (int32_t)op.ts);

  AppMessageResult send = app_message_outbox_send();
  if (send == APP_MSG_OK) {
    water_mark_inflight(&s_state, op.seq);
  } else {
    APP_LOG(APP_LOG_LEVEL_WARNING, "flush: outbox_send failed (%d), seq %lu requeued",
            send, (unsigned long)op.seq);
  }
}

static void send_request_sync(void) {
  if (s_state.inflight) return;
  DictionaryIterator *out;
  if (app_message_outbox_begin(&out) != APP_MSG_OK) return;
  dict_write_uint8(out, MESSAGE_KEY_RequestSync, 1);
  app_message_outbox_send();
}

// Push the watch's (just-changed) daily goal to the phone. The phone adopts it
// and echoes it back; water_apply_remote clears goal_dirty on the matching echo.
static void send_goal(void) {
  if (s_state.inflight) return;
  DictionaryIterator *out;
  if (app_message_outbox_begin(&out) != APP_MSG_OK) return;
  dict_write_int32(out, MESSAGE_KEY_GoalOz, (int32_t)s_state.goal_oz);
  app_message_outbox_send();
}

static void send_remove_last(void) {
  if (s_state.inflight) return;
  DictionaryIterator *out;
  if (app_message_outbox_begin(&out) != APP_MSG_OK) return;
  dict_write_uint8(out, MESSAGE_KEY_RemoveLast, 1);
  dict_write_int32(out, MESSAGE_KEY_WatchSeq, (int32_t)water_take_seq(&s_state));
  // Send the watch's clock so the phone removes from the day the user is looking
  // at, not whatever "today" happens to be when the phone processes the message
  // (e.g. across a midnight rollover).
  dict_write_int32(out, MESSAGE_KEY_LogTs, (int32_t)time(NULL));
  persist_write_int(PK_NEXT_SEQ, (int)s_state.next_seq);
  app_message_outbox_send();
}

static void outbox_sent(DictionaryIterator *iter, void *context) {
  // Only a queue op sets the in-flight flag; nothing else is sent while one is pending.
  if (s_state.inflight) {
    water_ack_inflight(&s_state);
    save_queue();
    redraw();
  }
  try_flush();
}

static void outbox_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
  APP_LOG(APP_LOG_LEVEL_WARNING, "outbox failed (%d) — op requeued, %d pending",
          reason, s_state.queue_len);
  water_clear_inflight(&s_state);
  redraw();  // sync dot stays lit while the op is still queued
}

// ---------------------------------------------------------------------------
// AppMessage — inbound
// ---------------------------------------------------------------------------

static void inbox_received(DictionaryIterator *iter, void *context) {
  Tuple *goal = dict_find(iter, MESSAGE_KEY_GoalOz);
  Tuple *today = dict_find(iter, MESSAGE_KEY_TodayOz);

  bool adopt_total = today && water_should_adopt_total(&s_state);
  bool was_goal_dirty = s_state.goal_dirty;
  water_apply_remote(&s_state,
                     goal != NULL, goal ? goal->value->int32 : 0,
                     today != NULL, today ? today->value->int32 : 0);

  if (goal) persist_write_int(PK_GOAL, s_state.goal_oz);
  // Persist the dirty flag whenever the phone's echo confirmed our goal change.
  if (was_goal_dirty && !s_state.goal_dirty) persist_write_int(PK_GOAL_DIRTY, 0);
  if (adopt_total) persist_write_int(PK_LOCAL_TOTAL, s_state.local_total);

  redraw();
  if (s_menu_layer) menu_layer_reload_data(s_menu_layer);  // goal may have changed
  try_flush();  // connection is alive — good time to drain the queue
}

static void inbox_dropped(AppMessageResult reason, void *context) {
  APP_LOG(APP_LOG_LEVEL_WARNING, "inbox dropped (%d)", reason);
}

// ---------------------------------------------------------------------------
// History view (7-day chart + streak), pushed from the options menu
// ---------------------------------------------------------------------------

static void history_update_proc(Layer *layer, GContext *ctx) {
  GRect b = layer_get_bounds(layer);
  int goal = s_state.goal_oz > 0 ? s_state.goal_oz : DEFAULT_GOAL_OZ;

  int streak = water_streak(&s_state);
  if (streak > 0) {
    snprintf(s_hist_streak_buf, sizeof(s_hist_streak_buf), "%d day streak", streak);
  } else {
    snprintf(s_hist_streak_buf, sizeof(s_hist_streak_buf), "No streak yet");
  }
  graphics_context_set_text_color(ctx, GColorBlack);
  graphics_draw_text(ctx, s_hist_streak_buf, fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD),
                     GRect(0, 2, b.size.w, 24), GTextOverflowModeFill, GTextAlignmentCenter, NULL);

  const int n = 7;
  const int margin = 10;
  const int label_h = 16;
  int chart_top = 30;
  int chart_bottom = b.size.h - label_h - 4;
  int chart_h = chart_bottom - chart_top;
  if (chart_h < 10) chart_h = 10;

  const int gap = 4;
  int avail = b.size.w - 2 * margin;
  int bar_w = (avail - gap * (n - 1)) / n;
  if (bar_w < 4) bar_w = 4;
  int total_bars_w = bar_w * n + gap * (n - 1);
  int x0 = (b.size.w - total_bars_w) / 2;

  static const char letters[7] = { 'S', 'M', 'T', 'W', 'T', 'F', 'S' };

  for (int i = 0; i < n; i++) {
    int32_t day = s_state.today_day - (n - 1 - i);  // oldest at left, today at right
    int tot = water_total_for_day(&s_state, day);
    int capped = tot > goal ? goal : (tot < 0 ? 0 : tot);
    int bar_h = goal > 0 ? chart_h * capped / goal : 0;
    int x = x0 + i * (bar_w + gap);

    // Track outline so empty days are still visible on a white background.
    graphics_context_set_fill_color(ctx, PBL_IF_COLOR_ELSE(GColorLightGray, GColorWhite));
    graphics_fill_rect(ctx, GRect(x, chart_top, bar_w, chart_h), 0, GCornerNone);
    graphics_context_set_stroke_color(ctx, GColorBlack);
    graphics_draw_rect(ctx, GRect(x, chart_top, bar_w, chart_h));

    bool met = tot >= goal;
    GColor fill = met ? PBL_IF_COLOR_ELSE(GColorIslamicGreen, GColorBlack)
                      : PBL_IF_COLOR_ELSE(GColorVividCerulean, GColorBlack);
    graphics_context_set_fill_color(ctx, fill);
    graphics_fill_rect(ctx, GRect(x, chart_top + (chart_h - bar_h), bar_w, bar_h), 0, GCornerNone);

    char lbl[2] = { letters[water_day_of_week(day)], '\0' };
    graphics_context_set_text_color(ctx, GColorBlack);
    graphics_draw_text(ctx, lbl, fonts_get_system_font(FONT_KEY_GOTHIC_14),
                       GRect(x - 4, chart_bottom + 1, bar_w + 8, label_h),
                       GTextOverflowModeFill, GTextAlignmentCenter, NULL);
  }
}

static void history_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  s_history_layer = layer_create(layer_get_bounds(root));
  layer_set_update_proc(s_history_layer, history_update_proc);
  layer_add_child(root, s_history_layer);
}

static void history_window_unload(Window *window) {
  layer_destroy(s_history_layer);
  s_history_layer = NULL;
}

// ---------------------------------------------------------------------------
// Options menu (pushed on SELECT)
// ---------------------------------------------------------------------------

#define MENU_ROW_DRINK   0
#define MENU_ROW_GOAL    1
#define MENU_ROW_HISTORY 2
#define MENU_ROW_SYNC    3
#define MENU_ROWS        4

static uint16_t menu_num_rows(MenuLayer *m, uint16_t section, void *ctx) {
  return MENU_ROWS;
}

static void menu_draw_row(GContext *ctx, const Layer *cell, MenuIndex *idx, void *data) {
  switch (idx->row) {
    case MENU_ROW_DRINK:
      snprintf(s_drink_sub, sizeof(s_drink_sub), "%d oz", s_state.drink_oz);
      menu_cell_basic_draw(ctx, cell, "Drink size", s_drink_sub, NULL);
      break;
    case MENU_ROW_GOAL:
      snprintf(s_goal_sub, sizeof(s_goal_sub), "%d oz", s_state.goal_oz);
      menu_cell_basic_draw(ctx, cell, "Daily goal", s_goal_sub, NULL);
      break;
    case MENU_ROW_HISTORY: {
      int streak = water_streak(&s_state);
      if (streak > 0) {
        snprintf(s_hist_sub, sizeof(s_hist_sub), "%d day streak", streak);
      } else {
        snprintf(s_hist_sub, sizeof(s_hist_sub), "7-day chart");
      }
      menu_cell_basic_draw(ctx, cell, "History", s_hist_sub, NULL);
      break;
    }
    case MENU_ROW_SYNC:
      menu_cell_basic_draw(ctx, cell, "Sync now", NULL, NULL);
      break;
  }
}

static void menu_select(MenuLayer *m, MenuIndex *idx, void *data) {
  switch (idx->row) {
    case MENU_ROW_DRINK:
      s_state.drink_oz = water_next_drink_size(s_state.drink_oz);
      persist_write_int(PK_DRINK, s_state.drink_oz);
      menu_layer_reload_data(m);
      break;
    case MENU_ROW_GOAL:
      water_change_goal(&s_state);  // cycles the goal + marks it dirty
      persist_write_int(PK_GOAL, s_state.goal_oz);
      persist_write_int(PK_GOAL_DIRTY, 1);
      menu_layer_reload_data(m);
      redraw();      // goal drives the ring + sub-label on the main screen
      send_goal();   // propagate to the phone (echo clears goal_dirty)
      break;
    case MENU_ROW_HISTORY:
      window_stack_push(s_history_window, true);
      break;
    case MENU_ROW_SYNC:
      send_request_sync();
      try_flush();
      window_stack_pop(true);
      break;
  }
}

static void options_window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(root);

  s_menu_layer = menu_layer_create(bounds);
  menu_layer_set_callbacks(s_menu_layer, NULL, (MenuLayerCallbacks){
    .get_num_rows = menu_num_rows,
    .draw_row = menu_draw_row,
    .select_click = menu_select,
  });
#if defined(PBL_COLOR)
  menu_layer_set_highlight_colors(s_menu_layer, GColorVividCerulean, GColorWhite);
#endif
  menu_layer_set_click_config_onto_window(s_menu_layer, window);
  layer_add_child(root, menu_layer_get_layer(s_menu_layer));
}

static void options_window_unload(Window *window) {
  menu_layer_destroy(s_menu_layer);
  s_menu_layer = NULL;
}

// ---------------------------------------------------------------------------
// Buttons
// ---------------------------------------------------------------------------

static void up_click_handler(ClickRecognizerRef recognizer, void *context) {
  bool was_under = !goal_reached();
  if (!water_enqueue_add(&s_state, (uint32_t)time(NULL))) return;  // queue full
  persist_write_int(PK_NEXT_SEQ, (int)s_state.next_seq);
  persist_write_int(PK_LOCAL_TOTAL, s_state.local_total);
  save_queue();
  redraw();
  if (was_under && goal_reached()) vibes_short_pulse();  // celebrate hitting the goal
  try_flush();
}

static void select_click_handler(ClickRecognizerRef recognizer, void *context) {
  window_stack_push(s_options_window, true);
}

static void down_click_handler(ClickRecognizerRef recognizer, void *context) {
  if (water_undo_pending(&s_state)) {
    // Undid the most recent unsynced add locally — nothing to remove on the phone.
    persist_write_int(PK_LOCAL_TOTAL, s_state.local_total);
    save_queue();
    redraw();
    return;
  }
  // Nothing pending: subtract locally (works standalone) and, if a phone is
  // connected, mirror the removal so the two stay in agreement.
  if (water_subtract(&s_state) > 0) {
    persist_write_int(PK_LOCAL_TOTAL, s_state.local_total);
    redraw();
    send_remove_last();
  }
}

static void click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_UP, up_click_handler);
  window_single_click_subscribe(BUTTON_ID_SELECT, select_click_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, down_click_handler);
}

// ---------------------------------------------------------------------------
// Retry timer (runs while the app is open)
// ---------------------------------------------------------------------------

static void retry_cb(void *data) {
  maybe_rollover();  // catch a midnight crossing while the app is left open
  try_flush();
  if (s_state.goal_dirty) send_goal();  // re-push an unconfirmed goal change
  s_retry_timer = app_timer_register(RETRY_MS, retry_cb, NULL);
}

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------

static void window_load(Window *window) {
  window_set_background_color(window, GColorWhite);
  Layer *root = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(root);

  // Content area = everything left of the action bar; the ring and readout
  // center over the full window height (no clock/status bar takes any room).
  int16_t content_w = bounds.size.w - ACTION_BAR_WIDTH;
  int16_t cy = bounds.size.h / 2;

  // Ring fills the content area.
  s_ring_layer = layer_create(GRect(0, 0, content_w, bounds.size.h));
  layer_set_update_proc(s_ring_layer, ring_update_proc);
  layer_add_child(root, s_ring_layer);

  // Big total (number only): its midpoint sits on the watch's vertical center,
  // with the goal label below it.
  s_amount_layer = text_layer_create(GRect(0, cy - 28, content_w, 44));
  text_layer_set_background_color(s_amount_layer, GColorClear);
  text_layer_set_text_color(s_amount_layer, GColorBlack);
  text_layer_set_text_alignment(s_amount_layer, GTextAlignmentCenter);
  text_layer_set_font(s_amount_layer, fonts_get_system_font(FONT_KEY_BITHAM_42_BOLD));
  layer_add_child(root, text_layer_get_layer(s_amount_layer));

  // "/ <goal> oz" under the total.
  s_sub_layer = text_layer_create(GRect(0, cy + 18, content_w, 22));
  text_layer_set_background_color(s_sub_layer, GColorClear);
  text_layer_set_text_color(s_sub_layer, GColorBlack);
  text_layer_set_text_alignment(s_sub_layer, GTextAlignmentCenter);
  text_layer_set_font(s_sub_layer, fonts_get_system_font(FONT_KEY_GOTHIC_18));
  layer_add_child(root, text_layer_get_layer(s_sub_layer));

  // Sync dot in the top-left corner, shown while ops are pending.
  s_sync_layer = layer_create(GRect(2, 2, 14, 14));
  layer_set_update_proc(s_sync_layer, sync_update_proc);
  layer_add_child(root, s_sync_layer);

  // Action bar: UP = add, SELECT = options, DOWN = undo.
  s_action_bar = action_bar_layer_create();
  // Black control column: reserves blue exclusively for the progress ring
  // (the data), and gives the white button icons maximum contrast.
  action_bar_layer_set_background_color(s_action_bar, GColorBlack);
  action_bar_layer_set_icon(s_action_bar, BUTTON_ID_UP, s_icon_plus);
  action_bar_layer_set_icon(s_action_bar, BUTTON_ID_SELECT, s_icon_more);
  action_bar_layer_set_icon(s_action_bar, BUTTON_ID_DOWN, s_icon_minus);
  action_bar_layer_set_click_config_provider(s_action_bar, click_config_provider);
  action_bar_layer_add_to_window(s_action_bar, window);

  redraw();
}

static void window_unload(Window *window) {
  action_bar_layer_destroy(s_action_bar);
  layer_destroy(s_sync_layer);
  text_layer_destroy(s_sub_layer);
  text_layer_destroy(s_amount_layer);
  layer_destroy(s_ring_layer);
}

// ---------------------------------------------------------------------------
// App lifecycle
// ---------------------------------------------------------------------------

static void init(void) {
  load_state();
  maybe_rollover();  // reset/archive if the day changed since we last ran

  s_icon_plus = gbitmap_create_with_resource(RESOURCE_ID_IMG_AB_PLUS);
  s_icon_more = gbitmap_create_with_resource(RESOURCE_ID_IMG_AB_MORE);
  s_icon_minus = gbitmap_create_with_resource(RESOURCE_ID_IMG_AB_MINUS);

  app_message_register_inbox_received(inbox_received);
  app_message_register_inbox_dropped(inbox_dropped);
  app_message_register_outbox_sent(outbox_sent);
  app_message_register_outbox_failed(outbox_failed);
  app_message_open(app_message_inbox_size_maximum(), app_message_outbox_size_maximum());

  s_options_window = window_create();
  window_set_window_handlers(s_options_window, (WindowHandlers){
    .load = options_window_load,
    .unload = options_window_unload,
  });

  s_history_window = window_create();
  window_set_background_color(s_history_window, GColorWhite);
  window_set_window_handlers(s_history_window, (WindowHandlers){
    .load = history_window_load,
    .unload = history_window_unload,
  });

  s_window = window_create();
  window_set_window_handlers(s_window, (WindowHandlers){
    .load = window_load,
    .unload = window_unload,
  });
  window_stack_push(s_window, true);

  // Drain anything queued from a previous session, then ask for the latest total.
  if (s_state.queue_len > 0) {
    try_flush();
  } else {
    send_request_sync();
  }
  s_retry_timer = app_timer_register(RETRY_MS, retry_cb, NULL);
}

static void deinit(void) {
  if (s_retry_timer) {
    app_timer_cancel(s_retry_timer);
    s_retry_timer = NULL;
  }
  window_destroy(s_history_window);
  window_destroy(s_options_window);
  window_destroy(s_window);
  gbitmap_destroy(s_icon_plus);
  gbitmap_destroy(s_icon_more);
  gbitmap_destroy(s_icon_minus);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}
