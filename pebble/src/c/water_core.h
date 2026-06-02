#ifndef WATER_CORE_H
#define WATER_CORE_H

// ---------------------------------------------------------------------------
// water_core — the UI-free, SDK-free heart of the Water watchapp.
//
// All of the offline-sync queue logic, the optimistic total, and the ring
// math live here as pure functions over a single WaterState struct. Nothing
// in this file touches the Pebble SDK (no persist_*, app_message_*, layers,
// or time()), so it compiles and runs on a plain host C compiler and can be
// unit-tested without a watch, an emulator, or the Pebble SDK.
//
// water.c owns the side effects: persistence, AppMessage, timers, and the UI.
// It keeps one WaterState, calls into here to mutate it, and persists/redraws
// afterwards.
// ---------------------------------------------------------------------------

#include <stdint.h>
#include <stdbool.h>

#define DEFAULT_GOAL_OZ 64  // matches WT_GOAL_DEFAULT on Android
#define GLASS_OZ        8   // matches WaterRepository.INCREMENT
#define MAX_PENDING     16  // queue cap (16 * 12B = 192B, under the 256B persist limit)

// Past days kept for the history chart (7) and streak counting. 30 * 8B = 240B,
// under the 256B persist limit.
#define HISTORY_DAYS    30

// Selectable drink sizes and daily goals offered by the options menu. Kept
// here (rather than in the UI) so the cycling logic stays host-testable.
#define WATER_DRINK_SIZE_COUNT 4
#define WATER_GOAL_COUNT       5
extern const int WATER_DRINK_SIZES[WATER_DRINK_SIZE_COUNT];
extern const int WATER_GOALS[WATER_GOAL_COUNT];

typedef struct {
  uint32_t seq;     // unique, monotonic id for dedupe on the phone
  int32_t amount;   // oz logged
  uint32_t ts;      // unix seconds, when logged on the watch
} PendingAdd;

typedef struct {
  int32_t day;      // serial day number (days since 1970-01-01); 0 = empty
  int total;        // oz logged that day
} DayRecord;

typedef struct {
  int local_total;            // optimistic display total for today
  int goal_oz;
  int drink_oz;              // oz added per UP tap (configurable in options)
  int32_t today_day;          // serial day local_total belongs to (0 = unknown)
  DayRecord history[HISTORY_DAYS];  // past days, index 0 = most recent
  int history_len;
  uint32_t next_seq;
  PendingAdd queue[MAX_PENDING];
  int queue_len;
  bool inflight;              // a queue op is currently awaiting ACK
  uint32_t inflight_seq;
  bool goal_dirty;           // a watch-side goal change not yet confirmed by the phone
} WaterState;

// Reset to an empty state with the default goal.
void water_init(WaterState *s);

// Enqueue a "+1 glass" op stamped with `now`, bumping the optimistic total.
// Returns false (and changes nothing) when the queue is already at MAX_PENDING.
bool water_enqueue_add(WaterState *s, uint32_t now);

// Undo the most recent *unsynced* add locally. Returns true if an op was
// dropped, or false when the queue is empty (caller should fall back to
// water_subtract for a standalone decrement, and/or ask the phone to remove).
bool water_undo_pending(WaterState *s);

// Subtract one drink from today's total locally, flooring at 0. Returns the
// amount actually removed (0 when already empty). Used for the standalone DOWN
// path when there is no unsynced add left to undo.
int water_subtract(WaterState *s);

// Peek the op that should be flushed next. Returns false when nothing can be
// sent right now (queue empty or a send is already in flight).
bool water_peek_flush(const WaterState *s, PendingAdd *out);

// Record that the op with `seq` is now in flight (awaiting ACK).
void water_mark_inflight(WaterState *s, uint32_t seq);

// The in-flight op was ACKed: remove it from the queue by seq and clear the
// in-flight flag. No-op when nothing is in flight.
void water_ack_inflight(WaterState *s);

// The in-flight send failed: clear the flag, leaving the op queued for retry.
void water_clear_inflight(WaterState *s);

// Apply an inbound update from the phone. The goal is adopted unless the watch
// has an unsynced goal change of its own (goal_dirty) — that would clobber a
// just-made change with the phone's stale echo. The total is adopted only when
// fully synced (empty queue and no in-flight op), so an echo can never clobber
// optimistic logs.
void water_apply_remote(WaterState *s, bool has_goal, int goal,
                        bool has_today, int today);

// Cycle the daily goal to the next option and mark it dirty (a watch-originated
// change the phone hasn't confirmed yet). Returns the new goal.
int water_change_goal(WaterState *s);

// The watch's dirty goal was confirmed by the phone (it echoed back a matching
// goal): clear the dirty flag so future echoes are adopted again.
void water_confirm_goal(WaterState *s);

// True when applying a remote `today` would actually change the local total
// (i.e. the state is fully synced). Lets the caller decide whether to persist.
bool water_should_adopt_total(const WaterState *s);

// Ring fill end-angle for the given full-circle angle (Pebble's
// TRIG_MAX_ANGLE). Clamps the total to [0, goal] and treats a non-positive
// goal as the default.
int32_t water_ring_end_angle(const WaterState *s, int32_t trig_max_angle);

// Clamp queue_len into [0, MAX_PENDING] after loading from persistence.
void water_clamp_queue(WaterState *s);

// Take the next seq value, advancing the counter.
uint32_t water_take_seq(WaterState *s);

// Options cycling: return the next value after `current` in the option list,
// wrapping around. If `current` isn't a listed option, returns the first one.
int water_next_drink_size(int current);
int water_next_goal(int current);

// ---- Calendar / history / streak ------------------------------------------

// Serial day number (days since 1970-01-01) for a proleptic Gregorian date.
// Lets the SDK side turn a localtime y/m/d into a comparable day key without
// pulling time() into the core. Contiguous across months and years, so
// consecutive calendar days differ by exactly 1.
int32_t water_day_serial(int year, int month, int day);

// Day of week for a serial day: 0 = Sunday .. 6 = Saturday.
int water_day_of_week(int32_t day);

// Push a finished day's total onto the front of the history ring, dropping the
// oldest record once it is full.
void water_history_push(WaterState *s, int32_t day, int total);

// Roll the state forward to `today` (a serial day). On the first run
// (today_day == 0) it simply adopts `today`. When the day advances it archives
// the day being left into history and resets the running total to 0. A
// backwards jump (clock moved back) re-bases the day without archiving. Returns
// true when it advanced the day (so the caller knows to persist the reset).
bool water_rollover(WaterState *s, int32_t today);

// Total logged on serial `day`: today's running total if it's today, else the
// archived value, or 0 when the day is not recorded.
int water_total_for_day(const WaterState *s, int32_t day);

// Merge a (day, total) pair from the other device, keeping the larger total for
// that day (so gaps fill and partial syncs heal without ever double-counting).
// Today updates local_total; archived days update or insert into history
// (kept sorted newest-first, oldest dropped when full). No-op for day/total <= 0.
void water_history_merge(WaterState *s, int32_t day, int total);

// Consecutive days, ending at today, whose total met the current goal. A
// today that hasn't reached the goal yet does not break the streak: counting
// resumes from yesterday so an in-progress day still shows the run so far.
int water_streak(const WaterState *s);

// Clamp history_len into [0, HISTORY_DAYS] after loading from persistence.
void water_clamp_history(WaterState *s);

#endif  // WATER_CORE_H
