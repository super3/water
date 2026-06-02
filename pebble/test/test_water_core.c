// Host unit tests for water_core — the UI/SDK-free heart of the watchapp.
//
// Build & run:  cd pebble/test && make test
// No Pebble SDK, emulator, or watch required; just a C compiler.

#include "../src/c/water_core.h"

#include <stdio.h>
#include <string.h>

// Pebble's full-circle angle (1 << 16). Passed explicitly so the core stays
// SDK-free; we mirror the real value here to exercise the ring math.
#define TRIG_MAX 65536

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(cond)                                                     \
  do {                                                                  \
    g_checks++;                                                         \
    if (!(cond)) {                                                      \
      g_failed++;                                                       \
      printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);          \
    }                                                                   \
  } while (0)

// ---------------------------------------------------------------------------

static void test_init_defaults(void) {
  WaterState s;
  water_init(&s);
  CHECK(s.local_total == 0);
  CHECK(s.goal_oz == DEFAULT_GOAL_OZ);
  CHECK(s.drink_oz == GLASS_OZ);
  CHECK(s.next_seq == 0);
  CHECK(s.queue_len == 0);
  CHECK(s.inflight == false);
}

static void test_drink_size_cycle_and_enqueue(void) {
  // Cycling walks the option list and wraps around.
  CHECK(water_next_drink_size(8) == 12);
  CHECK(water_next_drink_size(12) == 16);
  CHECK(water_next_drink_size(16) == 24);
  CHECK(water_next_drink_size(24) == 8);              // wraps
  CHECK(water_next_drink_size(999) == WATER_DRINK_SIZES[0]);  // unknown snaps to first

  // Enqueue logs the configured drink size, not a hardcoded glass.
  WaterState s;
  water_init(&s);
  s.drink_oz = 16;
  CHECK(water_enqueue_add(&s, 100) == true);
  CHECK(s.local_total == 16);
  CHECK(s.queue[0].amount == 16);

  // A zero/garbage drink size falls back to GLASS_OZ rather than logging 0.
  s.drink_oz = 0;
  CHECK(water_enqueue_add(&s, 101) == true);
  CHECK(s.queue[1].amount == GLASS_OZ);
}

static void test_goal_cycle(void) {
  CHECK(water_next_goal(48) == 64);
  CHECK(water_next_goal(128) == 48);                  // wraps
  CHECK(water_next_goal(7) == WATER_GOALS[0]);        // unknown snaps to first
}

static void test_enqueue_add(void) {
  WaterState s;
  water_init(&s);

  CHECK(water_enqueue_add(&s, 1000) == true);
  CHECK(s.queue_len == 1);
  CHECK(s.local_total == GLASS_OZ);
  CHECK(s.queue[0].amount == GLASS_OZ);
  CHECK(s.queue[0].ts == 1000);
  CHECK(s.queue[0].seq == 0);

  CHECK(water_enqueue_add(&s, 1001) == true);
  CHECK(s.queue_len == 2);
  CHECK(s.local_total == 2 * GLASS_OZ);
  CHECK(s.queue[1].seq == 1);  // seq is monotonic
}

static void test_enqueue_respects_cap(void) {
  WaterState s;
  water_init(&s);
  for (int i = 0; i < MAX_PENDING; i++) {
    CHECK(water_enqueue_add(&s, 1000 + i) == true);
  }
  CHECK(s.queue_len == MAX_PENDING);
  int total_before = s.local_total;

  // One past the cap is refused and changes nothing.
  CHECK(water_enqueue_add(&s, 9999) == false);
  CHECK(s.queue_len == MAX_PENDING);
  CHECK(s.local_total == total_before);
}

static void test_undo_pending(void) {
  WaterState s;
  water_init(&s);
  water_enqueue_add(&s, 1000);
  water_enqueue_add(&s, 1001);

  CHECK(water_undo_pending(&s) == true);
  CHECK(s.queue_len == 1);
  CHECK(s.local_total == GLASS_OZ);

  CHECK(water_undo_pending(&s) == true);
  CHECK(s.queue_len == 0);
  CHECK(s.local_total == 0);

  // Nothing left to undo locally.
  CHECK(water_undo_pending(&s) == false);
  CHECK(s.queue_len == 0);
  CHECK(s.local_total == 0);
}

static void test_peek_flush(void) {
  WaterState s;
  water_init(&s);
  PendingAdd op;

  // Empty queue: nothing to flush.
  CHECK(water_peek_flush(&s, &op) == false);

  water_enqueue_add(&s, 1000);
  water_enqueue_add(&s, 1001);
  CHECK(water_peek_flush(&s, &op) == true);
  CHECK(op.seq == 0);   // front of the queue
  CHECK(op.ts == 1000);

  // While a send is in flight, nothing new is offered.
  water_mark_inflight(&s, op.seq);
  CHECK(water_peek_flush(&s, &op) == false);
}

static void test_ack_removes_inflight_op(void) {
  WaterState s;
  water_init(&s);
  water_enqueue_add(&s, 1000);  // seq 0
  water_enqueue_add(&s, 1001);  // seq 1

  PendingAdd op;
  water_peek_flush(&s, &op);
  water_mark_inflight(&s, op.seq);  // seq 0 in flight

  water_ack_inflight(&s);
  CHECK(s.inflight == false);
  CHECK(s.queue_len == 1);
  CHECK(s.queue[0].seq == 1);   // remaining op shifted to the front
  // The optimistic total is untouched by an ACK — it was counted at enqueue.
  CHECK(s.local_total == 2 * GLASS_OZ);
}

static void test_ack_matches_by_seq_not_position(void) {
  // outbox_sent removes by inflight_seq, so a tail change while an op is in
  // flight must not drop the wrong record.
  WaterState s;
  water_init(&s);
  water_enqueue_add(&s, 1000);  // seq 0
  water_enqueue_add(&s, 1001);  // seq 1
  water_enqueue_add(&s, 1002);  // seq 2

  PendingAdd op;
  water_peek_flush(&s, &op);         // seq 0
  water_mark_inflight(&s, op.seq);

  // A late add lands while seq 0 is in flight.
  water_enqueue_add(&s, 1003);       // seq 3, appended

  water_ack_inflight(&s);            // must remove seq 0 specifically
  CHECK(s.queue_len == 3);
  CHECK(s.queue[0].seq == 1);
  CHECK(s.queue[1].seq == 2);
  CHECK(s.queue[2].seq == 3);
}

static void test_ack_without_inflight_is_noop(void) {
  WaterState s;
  water_init(&s);
  water_enqueue_add(&s, 1000);
  water_ack_inflight(&s);  // nothing in flight
  CHECK(s.queue_len == 1);
}

static void test_ack_with_unknown_seq_clears_flag(void) {
  // inflight is set, but the seq isn't in the queue (e.g. it was already undone
  // locally before the ACK arrived). The loop finds nothing; the flag still
  // clears and the queue is left intact.
  WaterState s;
  water_init(&s);
  water_enqueue_add(&s, 1000);   // seq 0
  water_mark_inflight(&s, 999);  // a seq not present in the queue
  water_ack_inflight(&s);
  CHECK(s.inflight == false);
  CHECK(s.queue_len == 1);       // nothing was removed
  CHECK(s.queue[0].seq == 0);
}

static void test_clear_inflight_keeps_queue(void) {
  WaterState s;
  water_init(&s);
  water_enqueue_add(&s, 1000);
  PendingAdd op;
  water_peek_flush(&s, &op);
  water_mark_inflight(&s, op.seq);

  water_clear_inflight(&s);  // send failed
  CHECK(s.inflight == false);
  CHECK(s.queue_len == 1);   // op stays queued for retry
  // ...and is offered again.
  CHECK(water_peek_flush(&s, &op) == true);
}

static void test_apply_remote_goal_always_adopted(void) {
  WaterState s;
  water_init(&s);
  water_enqueue_add(&s, 1000);  // not synced

  water_apply_remote(&s, true, 96, false, 0);
  CHECK(s.goal_oz == 96);  // goal updates even with a pending queue
}

static void test_change_goal_marks_dirty(void) {
  WaterState s;
  water_init(&s);  // goal 64, not dirty
  CHECK(s.goal_dirty == false);

  int g = water_change_goal(&s);
  CHECK(g == water_next_goal(64));  // cycled to the next option
  CHECK(s.goal_oz == g);
  CHECK(s.goal_dirty == true);      // now awaiting phone confirmation
}

static void test_dirty_goal_ignores_stale_echo(void) {
  WaterState s;
  water_init(&s);          // goal 64
  water_change_goal(&s);   // -> 80, dirty
  int mine = s.goal_oz;

  // The phone's pre-change echo (still 64) must NOT revert us while dirty.
  water_apply_remote(&s, true, 64, false, 0);
  CHECK(s.goal_oz == mine);
  CHECK(s.goal_dirty == true);
}

static void test_dirty_goal_cleared_by_matching_echo(void) {
  WaterState s;
  water_init(&s);
  int mine = water_change_goal(&s);  // dirty

  // The phone adopted our change and echoes it back: confirms + clears dirty.
  water_apply_remote(&s, true, mine, false, 0);
  CHECK(s.goal_oz == mine);
  CHECK(s.goal_dirty == false);

  // Once confirmed, later phone goal changes are adopted again.
  water_apply_remote(&s, true, 100, false, 0);
  CHECK(s.goal_oz == 100);
}

static void test_confirm_goal_clears_dirty(void) {
  WaterState s;
  water_init(&s);
  water_change_goal(&s);
  CHECK(s.goal_dirty == true);
  water_confirm_goal(&s);
  CHECK(s.goal_dirty == false);
}

static void test_apply_remote_total_adopted_when_synced(void) {
  WaterState s;
  water_init(&s);
  CHECK(water_should_adopt_total(&s) == true);

  water_apply_remote(&s, false, 0, true, 40);
  CHECK(s.local_total == 40);
}

static void test_apply_remote_total_ignored_with_pending_queue(void) {
  WaterState s;
  water_init(&s);
  water_enqueue_add(&s, 1000);  // optimistic +8
  CHECK(water_should_adopt_total(&s) == false);

  // An echo of the phone's (stale) total must not clobber the optimistic log.
  water_apply_remote(&s, false, 0, true, 0);
  CHECK(s.local_total == GLASS_OZ);
}

static void test_apply_remote_total_ignored_while_inflight(void) {
  WaterState s;
  water_init(&s);
  water_enqueue_add(&s, 1000);
  PendingAdd op;
  water_peek_flush(&s, &op);
  water_mark_inflight(&s, op.seq);
  // Even with the op in flight (still in the queue), don't adopt.
  CHECK(water_should_adopt_total(&s) == false);

  water_apply_remote(&s, false, 0, true, 999);
  CHECK(s.local_total == GLASS_OZ);
}

static void test_ring_end_angle(void) {
  WaterState s;
  water_init(&s);  // goal 64

  s.local_total = 0;
  CHECK(water_ring_end_angle(&s, TRIG_MAX) == 0);

  s.local_total = 32;  // half of 64
  CHECK(water_ring_end_angle(&s, TRIG_MAX) == TRIG_MAX / 2);

  s.local_total = 64;  // exactly the goal -> full ring
  CHECK(water_ring_end_angle(&s, TRIG_MAX) == TRIG_MAX);

  s.local_total = 200;  // over the goal -> clamped to full
  CHECK(water_ring_end_angle(&s, TRIG_MAX) == TRIG_MAX);

  s.local_total = -10;  // negative -> empty
  CHECK(water_ring_end_angle(&s, TRIG_MAX) == 0);
}

static void test_ring_end_angle_zero_goal(void) {
  WaterState s;
  water_init(&s);
  s.goal_oz = 0;        // a non-positive goal falls back to the default
  s.local_total = DEFAULT_GOAL_OZ;
  CHECK(water_ring_end_angle(&s, TRIG_MAX) == TRIG_MAX);
}

static void test_clamp_queue(void) {
  WaterState s;
  water_init(&s);

  s.queue_len = MAX_PENDING + 5;  // corrupt / oversized persist value
  water_clamp_queue(&s);
  CHECK(s.queue_len == MAX_PENDING);

  s.queue_len = -3;
  water_clamp_queue(&s);
  CHECK(s.queue_len == 0);

  s.queue_len = 4;  // in range -> untouched
  water_clamp_queue(&s);
  CHECK(s.queue_len == 4);
}

static void test_take_seq_advances(void) {
  WaterState s;
  water_init(&s);
  s.next_seq = 100;
  CHECK(water_take_seq(&s) == 100);
  CHECK(water_take_seq(&s) == 101);
  CHECK(s.next_seq == 102);
}

static void test_queue_fits_persist_limit(void) {
  // The comment in water_core.h promises "16 * 12B = 192B, under the 256B
  // persist limit". Guard those invariants so a struct change can't silently
  // blow the Pebble persist cap.
  CHECK(sizeof(PendingAdd) == 12);
  CHECK(MAX_PENDING * sizeof(PendingAdd) <= 256);
}

static void test_persist_blob_roundtrips(void) {
  // water.c persists the queue as a raw blob of queue_len records; emulate
  // that save/load to confirm the records survive a byte-for-byte copy.
  WaterState src;
  water_init(&src);
  water_enqueue_add(&src, 1000);
  water_enqueue_add(&src, 1001);
  water_enqueue_add(&src, 1002);

  unsigned char blob[MAX_PENDING * sizeof(PendingAdd)];
  size_t bytes = src.queue_len * sizeof(PendingAdd);
  memcpy(blob, src.queue, bytes);

  WaterState dst;
  water_init(&dst);
  dst.queue_len = src.queue_len;
  memcpy(dst.queue, blob, bytes);

  CHECK(dst.queue_len == 3);
  for (int i = 0; i < dst.queue_len; i++) {
    CHECK(dst.queue[i].seq == src.queue[i].seq);
    CHECK(dst.queue[i].amount == src.queue[i].amount);
    CHECK(dst.queue[i].ts == src.queue[i].ts);
  }
}

// ---- Calendar / history / streak / standalone subtract --------------------

static void test_init_history_empty(void) {
  WaterState s;
  water_init(&s);
  CHECK(s.today_day == 0);
  CHECK(s.history_len == 0);
}

static void test_subtract_floor(void) {
  WaterState s;
  water_init(&s);
  s.drink_oz = 8;
  s.local_total = 20;

  CHECK(water_subtract(&s) == 8);
  CHECK(s.local_total == 12);
  CHECK(water_subtract(&s) == 8);
  CHECK(s.local_total == 4);
  // Never goes negative: the last subtract only removes what's left.
  CHECK(water_subtract(&s) == 4);
  CHECK(s.local_total == 0);
  CHECK(water_subtract(&s) == 0);
  CHECK(s.local_total == 0);
}

static void test_subtract_uses_drink_size(void) {
  WaterState s;
  water_init(&s);
  s.drink_oz = 16;
  s.local_total = 40;
  CHECK(water_subtract(&s) == 16);
  CHECK(s.local_total == 24);
}

static void test_day_serial_known_and_contiguous(void) {
  CHECK(water_day_serial(1970, 1, 1) == 0);
  CHECK(water_day_serial(1970, 1, 2) == 1);
  CHECK(water_day_serial(2000, 1, 1) == 10957);
  // Contiguous across a month, a leap day, and a year boundary.
  CHECK(water_day_serial(2026, 6, 1) - water_day_serial(2026, 5, 31) == 1);
  CHECK(water_day_serial(2024, 3, 1) - water_day_serial(2024, 2, 29) == 1);
  CHECK(water_day_serial(2021, 1, 1) - water_day_serial(2020, 12, 31) == 1);
}

static void test_day_of_week(void) {
  CHECK(water_day_of_week(0) == 4);              // 1970-01-01 was a Thursday
  CHECK(water_day_of_week(10957) == 6);          // 2000-01-01 was a Saturday
  CHECK(water_day_of_week(water_day_serial(2026, 5, 31)) == 0);  // a Sunday
}

static void test_rollover_first_run(void) {
  WaterState s;
  water_init(&s);
  CHECK(water_rollover(&s, 100) == false);  // nothing to archive on first run
  CHECK(s.today_day == 100);
  CHECK(s.history_len == 0);
  CHECK(s.local_total == 0);
}

static void test_rollover_same_day_noop(void) {
  WaterState s;
  water_init(&s);
  water_rollover(&s, 100);
  s.local_total = 40;
  CHECK(water_rollover(&s, 100) == false);
  CHECK(s.local_total == 40);     // untouched
  CHECK(s.history_len == 0);
}

static void test_rollover_advances_archives_and_resets(void) {
  WaterState s;
  water_init(&s);
  water_rollover(&s, 100);
  s.local_total = 48;

  CHECK(water_rollover(&s, 101) == true);
  CHECK(s.today_day == 101);
  CHECK(s.local_total == 0);                 // fresh day
  CHECK(s.history_len == 1);
  CHECK(s.history[0].day == 100);
  CHECK(s.history[0].total == 48);           // yesterday archived
}

static void test_rollover_backwards_does_not_archive(void) {
  WaterState s;
  water_init(&s);
  water_rollover(&s, 100);
  s.local_total = 24;
  CHECK(water_rollover(&s, 95) == false);    // clock moved back
  CHECK(s.today_day == 95);
  CHECK(s.local_total == 24);                // kept, not reset
  CHECK(s.history_len == 0);                 // nothing archived
}

static void test_history_push_caps_and_orders(void) {
  WaterState s;
  water_init(&s);
  for (int i = 0; i < HISTORY_DAYS + 5; i++) {
    water_history_push(&s, 1000 + i, i);
  }
  CHECK(s.history_len == HISTORY_DAYS);
  CHECK(s.history[0].day == 1000 + HISTORY_DAYS + 4);  // newest at front
  CHECK(s.history[HISTORY_DAYS - 1].day == 1000 + 5);  // oldest survivor
}

static void test_total_for_day(void) {
  WaterState s;
  water_init(&s);
  s.today_day = 200;
  s.local_total = 30;
  water_history_push(&s, 198, 50);
  water_history_push(&s, 199, 64);

  CHECK(water_total_for_day(&s, 200) == 30);   // today
  CHECK(water_total_for_day(&s, 199) == 64);   // archived
  CHECK(water_total_for_day(&s, 198) == 50);
  CHECK(water_total_for_day(&s, 150) == 0);    // unrecorded
}

static void test_history_merge_inserts_missing_day(void) {
  WaterState s;
  water_init(&s);
  s.today_day = 200;
  s.local_total = 30;
  water_history_push(&s, 199, 64);   // only yesterday archived

  // A day the watch is missing (198) arrives from the phone.
  water_history_merge(&s, 198, 50);
  CHECK(s.history_len == 2);
  CHECK(water_total_for_day(&s, 198) == 50);
  // Inserted in newest-first order: 199 before 198.
  CHECK(s.history[0].day == 199);
  CHECK(s.history[1].day == 198);
}

static void test_history_merge_keeps_larger_total(void) {
  WaterState s;
  water_init(&s);
  s.today_day = 200;
  water_history_push(&s, 199, 40);

  water_history_merge(&s, 199, 64);   // incoming larger -> adopt
  CHECK(water_total_for_day(&s, 199) == 64);
  water_history_merge(&s, 199, 20);   // incoming smaller -> keep ours
  CHECK(water_total_for_day(&s, 199) == 64);
  CHECK(s.history_len == 1);           // no duplicate row
}

static void test_history_merge_today_uses_max(void) {
  WaterState s;
  water_init(&s);
  s.today_day = 200;
  s.local_total = 30;

  water_history_merge(&s, 200, 48);   // today, larger -> adopt
  CHECK(s.local_total == 48);
  CHECK(s.history_len == 0);           // today never enters the ring
  water_history_merge(&s, 200, 10);   // smaller -> unchanged
  CHECK(s.local_total == 48);
}

static void test_history_merge_ignores_nonpositive(void) {
  WaterState s;
  water_init(&s);
  s.today_day = 200;
  water_history_merge(&s, 0, 50);     // bad day
  water_history_merge(&s, 198, 0);    // bad total
  water_history_merge(&s, -5, 50);    // bad day
  CHECK(s.history_len == 0);
}

static void test_history_merge_caps_at_history_days(void) {
  WaterState s;
  water_init(&s);
  s.today_day = 1000;
  // Fill the ring completely with days 999 down to 999-(HISTORY_DAYS-1).
  for (int i = 0; i < HISTORY_DAYS; i++) {
    water_history_merge(&s, 999 - i, 64);
  }
  CHECK(s.history_len == HISTORY_DAYS);

  // A day older than everything kept is dropped (ring already full).
  int32_t too_old = 999 - HISTORY_DAYS;
  water_history_merge(&s, too_old, 64);
  CHECK(s.history_len == HISTORY_DAYS);
  CHECK(water_total_for_day(&s, too_old) == 0);

  // A genuinely new, newer day evicts the oldest to make room.
  int32_t oldest = 999 - (HISTORY_DAYS - 1);
  water_history_merge(&s, 1001, 72);   // newer than all -> inserted at front
  CHECK(s.history_len == HISTORY_DAYS);         // still capped
  CHECK(water_total_for_day(&s, 1001) == 72);   // new day present
  CHECK(water_total_for_day(&s, oldest) == 0);  // oldest evicted
  CHECK(s.history[0].day == 1001);              // newest-first preserved
}

static void test_streak_counts_today_and_back(void) {
  WaterState s;
  water_init(&s);          // goal 64
  s.today_day = 300;
  s.local_total = 64;      // today met
  // Push oldest-first so the ring holds 297..299 in chronological order.
  water_history_push(&s, 297, 64);
  water_history_push(&s, 298, 80);
  water_history_push(&s, 299, 64);
  CHECK(water_streak(&s) == 4);      // 297,298,299,300 all met
}

static void test_streak_today_in_progress(void) {
  WaterState s;
  water_init(&s);
  s.today_day = 300;
  s.local_total = 10;      // today not yet met -> still counts back from yesterday
  water_history_push(&s, 298, 64);
  water_history_push(&s, 299, 64);
  CHECK(water_streak(&s) == 2);      // 298,299; today pending, not broken
}

static void test_streak_breaks_on_gap_or_miss(void) {
  WaterState s;
  water_init(&s);
  s.today_day = 300;
  s.local_total = 64;      // today met
  water_history_push(&s, 299, 10);   // yesterday missed
  CHECK(water_streak(&s) == 1);      // only today

  water_init(&s);
  s.today_day = 300;
  s.local_total = 64;
  water_history_push(&s, 297, 64);   // 298 missing entirely (gap)
  water_history_push(&s, 299, 64);
  CHECK(water_streak(&s) == 2);      // 299,300; gap at 298 stops it
}

static void test_clamp_history(void) {
  WaterState s;
  water_init(&s);
  s.history_len = HISTORY_DAYS + 9;
  water_clamp_history(&s);
  CHECK(s.history_len == HISTORY_DAYS);
  s.history_len = -2;
  water_clamp_history(&s);
  CHECK(s.history_len == 0);
}

static void test_dayrecord_fits_persist_limit(void) {
  CHECK(sizeof(DayRecord) == 8);
  CHECK(HISTORY_DAYS * sizeof(DayRecord) <= 256);
}

// ---------------------------------------------------------------------------

#define RUN(fn)                          \
  do {                                   \
    int before = g_failed;               \
    fn();                                \
    printf("%-44s %s\n", #fn, g_failed == before ? "ok" : "FAILED"); \
  } while (0)

int main(void) {
  RUN(test_init_defaults);
  RUN(test_drink_size_cycle_and_enqueue);
  RUN(test_goal_cycle);
  RUN(test_enqueue_add);
  RUN(test_enqueue_respects_cap);
  RUN(test_undo_pending);
  RUN(test_peek_flush);
  RUN(test_ack_removes_inflight_op);
  RUN(test_ack_matches_by_seq_not_position);
  RUN(test_ack_without_inflight_is_noop);
  RUN(test_ack_with_unknown_seq_clears_flag);
  RUN(test_clear_inflight_keeps_queue);
  RUN(test_apply_remote_goal_always_adopted);
  RUN(test_change_goal_marks_dirty);
  RUN(test_dirty_goal_ignores_stale_echo);
  RUN(test_dirty_goal_cleared_by_matching_echo);
  RUN(test_confirm_goal_clears_dirty);
  RUN(test_apply_remote_total_adopted_when_synced);
  RUN(test_apply_remote_total_ignored_with_pending_queue);
  RUN(test_apply_remote_total_ignored_while_inflight);
  RUN(test_ring_end_angle);
  RUN(test_ring_end_angle_zero_goal);
  RUN(test_clamp_queue);
  RUN(test_take_seq_advances);
  RUN(test_queue_fits_persist_limit);
  RUN(test_persist_blob_roundtrips);

  RUN(test_init_history_empty);
  RUN(test_subtract_floor);
  RUN(test_subtract_uses_drink_size);
  RUN(test_day_serial_known_and_contiguous);
  RUN(test_day_of_week);
  RUN(test_rollover_first_run);
  RUN(test_rollover_same_day_noop);
  RUN(test_rollover_advances_archives_and_resets);
  RUN(test_rollover_backwards_does_not_archive);
  RUN(test_history_push_caps_and_orders);
  RUN(test_history_merge_inserts_missing_day);
  RUN(test_history_merge_keeps_larger_total);
  RUN(test_history_merge_today_uses_max);
  RUN(test_history_merge_ignores_nonpositive);
  RUN(test_history_merge_caps_at_history_days);
  RUN(test_total_for_day);
  RUN(test_streak_counts_today_and_back);
  RUN(test_streak_today_in_progress);
  RUN(test_streak_breaks_on_gap_or_miss);
  RUN(test_clamp_history);
  RUN(test_dayrecord_fits_persist_limit);

  printf("\n%d checks, %d failed\n", g_checks, g_failed);
  return g_failed == 0 ? 0 : 1;
}
