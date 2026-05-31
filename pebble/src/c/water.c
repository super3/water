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

// Bump whenever the on-disk PendingAdd layout changes (size or field order). An
// install persisted under an older schema has its queue dropped on load rather
// than reinterpreting a stale blob as the new struct (which would surface as
// bogus seqs/amounts). The scalar keys above are plain ints and stay stable.
#define QUEUE_SCHEMA 1

static Window *s_window;
static Layer *s_ring_layer;
static TextLayer *s_amount_layer;
static TextLayer *s_hint_layer;
static TextLayer *s_sync_layer;

static WaterState s_state;

static AppTimer *s_retry_timer;
static char s_amount_buf[32];
static char s_sync_buf[24];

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

static void load_state(void) {
  water_init(&s_state);
  s_state.local_total = persist_exists(PK_LOCAL_TOTAL) ? persist_read_int(PK_LOCAL_TOTAL) : 0;
  s_state.goal_oz = persist_exists(PK_GOAL) ? persist_read_int(PK_GOAL) : DEFAULT_GOAL_OZ;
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
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

static void redraw(void) {
  snprintf(s_amount_buf, sizeof(s_amount_buf), "%d / %d oz", s_state.local_total, s_state.goal_oz);
  text_layer_set_text(s_amount_layer, s_amount_buf);

  if (s_state.queue_len > 0) {
    snprintf(s_sync_buf, sizeof(s_sync_buf), "syncing %d", s_state.queue_len);
    text_layer_set_text(s_sync_layer, s_sync_buf);
  } else {
    text_layer_set_text(s_sync_layer, "");
  }

  if (s_ring_layer) layer_mark_dirty(s_ring_layer);
}

static void ring_update_proc(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);
  int32_t thickness = 12;

  // Centered square so the ring is a true circle (the screen is taller than wide).
  int16_t side = (bounds.size.w < bounds.size.h ? bounds.size.w : bounds.size.h) - 8;
  GRect square = GRect((bounds.size.w - side) / 2, (bounds.size.h - side) / 2, side, side);

  int32_t end_angle = water_ring_end_angle(&s_state, TRIG_MAX_ANGLE);

  graphics_context_set_fill_color(ctx, PBL_IF_COLOR_ELSE(GColorDarkGray, GColorBlack));
  graphics_fill_radial(ctx, square, GOvalScaleModeFitCircle, thickness, 0, TRIG_MAX_ANGLE);

  graphics_context_set_fill_color(ctx, PBL_IF_COLOR_ELSE(GColorVividCerulean, GColorWhite));
  graphics_fill_radial(ctx, square, GOvalScaleModeFitCircle, thickness, 0, end_angle);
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
}

// ---------------------------------------------------------------------------
// AppMessage — inbound
// ---------------------------------------------------------------------------

static void inbox_received(DictionaryIterator *iter, void *context) {
  Tuple *goal = dict_find(iter, MESSAGE_KEY_GoalOz);
  Tuple *today = dict_find(iter, MESSAGE_KEY_TodayOz);

  bool adopt_total = today && water_should_adopt_total(&s_state);
  water_apply_remote(&s_state,
                     goal != NULL, goal ? goal->value->int32 : 0,
                     today != NULL, today ? today->value->int32 : 0);

  if (goal) persist_write_int(PK_GOAL, s_state.goal_oz);
  if (adopt_total) persist_write_int(PK_LOCAL_TOTAL, s_state.local_total);

  redraw();
  try_flush();  // connection is alive — good time to drain the queue
}

static void inbox_dropped(AppMessageResult reason, void *context) {
  APP_LOG(APP_LOG_LEVEL_WARNING, "inbox dropped (%d)", reason);
}

// ---------------------------------------------------------------------------
// Buttons
// ---------------------------------------------------------------------------

static void up_click_handler(ClickRecognizerRef recognizer, void *context) {
  if (!water_enqueue_add(&s_state, (uint32_t)time(NULL))) return;  // queue full
  persist_write_int(PK_NEXT_SEQ, (int)s_state.next_seq);
  persist_write_int(PK_LOCAL_TOTAL, s_state.local_total);
  save_queue();
  redraw();
  try_flush();
}

static void down_click_handler(ClickRecognizerRef recognizer, void *context) {
  if (water_undo_pending(&s_state)) {
    // Undid the most recent unsynced add locally — nothing to remove on the phone.
    persist_write_int(PK_LOCAL_TOTAL, s_state.local_total);
    save_queue();
    redraw();
  } else {
    // Nothing pending: ask the phone to delete its most recent entry (online).
    send_remove_last();
  }
}

static void click_config_provider(void *context) {
  window_single_click_subscribe(BUTTON_ID_UP, up_click_handler);
  window_single_click_subscribe(BUTTON_ID_DOWN, down_click_handler);
}

// ---------------------------------------------------------------------------
// Retry timer (runs while the app is open)
// ---------------------------------------------------------------------------

static void retry_cb(void *data) {
  try_flush();
  s_retry_timer = app_timer_register(RETRY_MS, retry_cb, NULL);
}

// ---------------------------------------------------------------------------
// Window
// ---------------------------------------------------------------------------

static void window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(root);

  s_ring_layer = layer_create(bounds);
  layer_set_update_proc(s_ring_layer, ring_update_proc);
  layer_add_child(root, s_ring_layer);

  s_amount_layer = text_layer_create(GRect(0, bounds.size.h / 2 - 22, bounds.size.w, 28));
  text_layer_set_background_color(s_amount_layer, GColorClear);
  text_layer_set_text_alignment(s_amount_layer, GTextAlignmentCenter);
  text_layer_set_font(s_amount_layer, fonts_get_system_font(FONT_KEY_GOTHIC_24_BOLD));
  layer_add_child(root, text_layer_get_layer(s_amount_layer));

  s_sync_layer = text_layer_create(GRect(0, bounds.size.h / 2 + 6, bounds.size.w, 16));
  text_layer_set_background_color(s_sync_layer, GColorClear);
  text_layer_set_text_alignment(s_sync_layer, GTextAlignmentCenter);
  text_layer_set_font(s_sync_layer, fonts_get_system_font(FONT_KEY_GOTHIC_14));
  layer_add_child(root, text_layer_get_layer(s_sync_layer));

  s_hint_layer = text_layer_create(GRect(0, bounds.size.h / 2 + 24, bounds.size.w, 18));
  text_layer_set_background_color(s_hint_layer, GColorClear);
  text_layer_set_text_alignment(s_hint_layer, GTextAlignmentCenter);
  text_layer_set_font(s_hint_layer, fonts_get_system_font(FONT_KEY_GOTHIC_14));
  text_layer_set_text(s_hint_layer, "UP +8   DN undo");
  layer_add_child(root, text_layer_get_layer(s_hint_layer));

  redraw();
}

static void window_unload(Window *window) {
  text_layer_destroy(s_hint_layer);
  text_layer_destroy(s_sync_layer);
  text_layer_destroy(s_amount_layer);
  layer_destroy(s_ring_layer);
}

// ---------------------------------------------------------------------------
// App lifecycle
// ---------------------------------------------------------------------------

static void init(void) {
  load_state();

  app_message_register_inbox_received(inbox_received);
  app_message_register_inbox_dropped(inbox_dropped);
  app_message_register_outbox_sent(outbox_sent);
  app_message_register_outbox_failed(outbox_failed);
  app_message_open(app_message_inbox_size_maximum(), app_message_outbox_size_maximum());

  s_window = window_create();
  window_set_click_config_provider(s_window, click_config_provider);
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
  window_destroy(s_window);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}
